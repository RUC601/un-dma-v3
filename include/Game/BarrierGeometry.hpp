#pragma once

#include "Game/Entity.hpp"
#include "Game/Structs.hpp"

#include <array>
#include <cmath>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

namespace OW::BarrierGeometry {

    struct Spec {
        float radius = 0.0f;          // > 0 => sphere barrier (Winston, Zarya)
        Vector3 halfExtents{};        // > 0 => oriented box barrier (Rein, Brig, Sigma, Ramattra)
        uint64_t ownerHero = 0;
        float maxOwnerDistance = 0.0f;
    };

    inline constexpr uint64_t NormalizeWorldObjectId(uint64_t id) noexcept {
        if (id == 0) return 0;
        if ((id & 0xffff000000000000ULL) != 0x0400000000000000ULL && id <= 0xffffffffULL)
            return id | 0x0400000000000000ULL;
        return id;
    }

    inline constexpr bool LookupBarrierSpec(uint64_t rawId, Spec& outSpec) noexcept {
        const uint64_t id = NormalizeWorldObjectId(rawId);
        switch (id) {
        case 0x04000000000001C3ULL: // Winston Barrier
            outSpec = Spec{5.0f, {}, 0, 0.0f};
            return true;
        case 0x04000000000003DAULL: // Zarya Projected Barrier
        case 0x04000000000013F4ULL: // Zarya Particle Barrier
            outSpec = Spec{1.5f, {}, 0, 0.0f};
            return true;
        case 0x040000000000011AULL: // Reinhardt Barrier
            outSpec = Spec{0.0f, Vector3(3.4f, 2.125f, 0.35f), eHero::HERO_REINHARDT, 6.0f};
            return true;
        case 0x0400000000002284ULL: // Brigitte Barrier
            outSpec = Spec{0.0f, Vector3(1.1f, 1.2f, 0.30f), eHero::HERO_BRIGITTE, 4.0f};
            return true;
        case 0x0400000000002D25ULL: // Sigma Barrier
            outSpec = Spec{0.0f, Vector3(3.25f, 2.25f, 0.55f), eHero::HERO_SIGMA, 40.0f};
            return true;
        case 0x040000000000343FULL: // Ramattra Barrier
            outSpec = Spec{0.0f, Vector3(3.4f, 2.125f, 0.35f), eHero::HERO_RAMATTRA, 40.0f};
            return true;
        default:
            return false;
        }
    }

    inline bool IsFiniteVec3(const Vector3& v) noexcept {
        return std::isfinite(v.X) && std::isfinite(v.Y) && std::isfinite(v.Z);
    }

    inline bool IsZeroVec3(const Vector3& v) noexcept {
        return v.X == 0.0f && v.Y == 0.0f && v.Z == 0.0f;
    }

    inline float DotVec3(const Vector3& a, const Vector3& b) noexcept {
        return a.X * b.X + a.Y * b.Y + a.Z * b.Z;
    }

    inline bool IsDeathmatchTeamKey(uint32_t teamKey) noexcept {
        return (teamKey & (1u << 0x1B)) != 0;
    }

    inline Vector3 ResolveOwnerAnchor(const c_entity& entity) noexcept {
        if (!IsZeroVec3(entity.pos) && IsFiniteVec3(entity.pos))
            return entity.pos;
        if (!IsZeroVec3(entity.chest_pos) && IsFiniteVec3(entity.chest_pos))
            return entity.chest_pos;
        if (!IsZeroVec3(entity.head_pos) && IsFiniteVec3(entity.head_pos))
            return entity.head_pos;
        return {};
    }

    inline std::optional<Vector3> ResolveOrientedBarrierNormal(
        const hpanddy& barrier,
        const Vector3& barrierPos,
        const c_entity& local,
        const std::vector<c_entity>& entities,
        uint64_t ownerHero,
        float maxOwnerDistance) noexcept
    {
        const c_entity* selected = nullptr;
        float bestDist = maxOwnerDistance;
        for (const auto& candidate : entities) {
            if (!candidate.Alive || candidate.is_dead)
                continue;
            if (candidate.HeroID != ownerHero)
                continue;
            if (local.address != 0 && candidate.address == local.address)
                continue;
            if (barrier.team_known && candidate.team_known &&
                !IsDeathmatchTeamKey(barrier.team_key) &&
                !IsDeathmatchTeamKey(candidate.team_key) &&
                barrier.team_key != candidate.team_key) {
                continue;
            }
            if (!barrier.team_known && local.team_known && candidate.team_known &&
                !IsDeathmatchTeamKey(local.team_key) &&
                !IsDeathmatchTeamKey(candidate.team_key) &&
                candidate.team_key == local.team_key) {
                continue;
            }
            const Vector3 ownerPos = ResolveOwnerAnchor(candidate);
            if (IsZeroVec3(ownerPos))
                continue;
            const float dx = barrierPos.X - ownerPos.X;
            const float dz = barrierPos.Z - ownerPos.Z;
            const float dist = std::sqrt(dx * dx + dz * dz);
            if (dist < bestDist) {
                bestDist = dist;
                selected = &candidate;
            }
        }
        if (!selected)
            return std::nullopt;

        const Vector3 ownerPos = ResolveOwnerAnchor(*selected);
        const float dx = barrierPos.X - ownerPos.X;
        const float dz = barrierPos.Z - ownerPos.Z;
        const float dist = std::sqrt(dx * dx + dz * dz);
        if (dist > 0.4f) {
            return Vector3(dx / dist, 0.0f, dz / dist);
        }
        if (selected->rotation_valid && std::isfinite(selected->Rot.X)) {
            return Vector3(std::sin(selected->Rot.X), 0.0f, std::cos(selected->Rot.X));
        }
        return std::nullopt;
    }

    inline bool SegmentIntersectsSphereBarrier(
        const Vector3& origin,
        const Vector3& delta,
        const Vector3& center,
        float radius) noexcept
    {
        const Vector3 start = origin - center;
        const float startSq = DotVec3(start, start);
        const float radiusSq = radius * radius;
        // Origin already inside the bubble does not block shots exiting the sphere.
        if (radiusSq >= startSq)
            return false;
        const float lenSq = DotVec3(delta, delta);
        if (lenSq < 1e-6f)
            return false;
        const float b = 2.0f * DotVec3(delta, start);
        const float discriminant = b * b - 4.0f * lenSq * (startSq - radiusSq);
        if (discriminant < 0.0f)
            return false;
        const float t = (-b - std::sqrt(discriminant)) / (2.0f * lenSq);
        return t > 0.02f && t < 0.98000002f;
    }

    inline bool SegmentIntersectsOrientedBarrier(
        const Vector3& origin,
        const Vector3& delta,
        const Vector3& center,
        const Vector3& normal,
        const Vector3& halfExtents) noexcept
    {
        // Segment must enter the front face of the shield.
        if (!(DotVec3(normal, delta) < 0.0f))
            return false;
        const Vector3 cross(-normal.Z, 0.0f, normal.X);
        const float crossLen = std::sqrt(DotVec3(cross, cross));
        if (crossLen < 0.5f)
            return false;
        const std::array<Vector3, 3> axes{{
            Vector3(cross.X / crossLen, 0.0f, cross.Z / crossLen),
            Vector3(0.0f, 1.0f, 0.0f),
            normal
        }};
        const std::array<float, 3> extents{{
            halfExtents.X,
            halfExtents.Y,
            halfExtents.Z
        }};
        const Vector3 start = origin - center;
        float entry = 0.0f;
        float exit = 1.0f;
        for (size_t axis = 0; axis < 3; ++axis) {
            const float s = DotVec3(axes[axis], start);
            const float d = DotVec3(axes[axis], delta);
            const float ext = extents[axis];
            if (std::abs(d) >= 1e-5f) {
                float low = (-ext - s) / d;
                float high = (ext - s) / d;
                if (low > high)
                    std::swap(low, high);
                entry = (std::fmax)(low, entry);
                exit = (std::fmin)(high, exit);
                if (entry > exit)
                    return false;
            } else if (std::abs(s) > ext) {
                return false;
            }
        }
        return exit >= 0.02f && entry <= 0.98000002f;
    }

    struct PreparedBarrier {
        Vector3 center{};
        Vector3 axisX{};
        Vector3 normal{};
        Vector3 halfExtents{};
        float radiusSq = 0.0f;
        bool isSphere = false;
    };

    // Per-frame pre-baked enemy barrier set (zero heap allocations).
    // Resolves scene/age/health/team filters, owner shield orientations, and OBB axes
    // once per evaluation tick instead of repeating O(dynamic * entities) scans + sqrt
    // for every multipoint, off-guidance bone, and trigger segment.
    class PreparedEnemyBarriers {
    public:
        static constexpr size_t kMaxBarriers = 24;

        void Prepare(const c_entity& local,
                     const std::vector<c_entity>& entities,
                     const std::vector<hpanddy>& dynamicObjects,
                     uint32_t nowTick,
                     uint64_t sceneGeneration) noexcept
        {
            count_ = 0;
            overflowed_ = false;
            overflowStartIndex_ = 0;
            fallbackLocal_ = &local;
            fallbackEntities_ = &entities;
            fallbackDynamic_ = &dynamicObjects;
            fallbackNowTick_ = nowTick;
            fallbackSceneGeneration_ = sceneGeneration;

            if (dynamicObjects.empty())
                return;

            constexpr uint32_t kMaxBarrierAgeMs = 250u;
            for (size_t idx = 0; idx < dynamicObjects.size(); ++idx) {
                const auto& obj = dynamicObjects[idx];
                if (obj.entityid == 0)
                    continue;
                if (sceneGeneration != 0 && obj.scene_generation != 0 &&
                    obj.scene_generation != sceneGeneration) {
                    continue;
                }
                if (nowTick != 0 && obj.position_tick_ms != 0 &&
                    static_cast<uint32_t>(nowTick - obj.position_tick_ms) > kMaxBarrierAgeMs) {
                    continue;
                }
                if (obj.health_known && obj.health_max > 1.0f && obj.health <= 0.0f)
                    continue;
                if (obj.team_known && local.team_known &&
                    !IsDeathmatchTeamKey(obj.team_key) &&
                    !IsDeathmatchTeamKey(local.team_key) &&
                    obj.team_key == local.team_key) {
                    continue;
                }

                Spec spec{};
                if (!LookupBarrierSpec(obj.entityid, spec))
                    continue;

                const Vector3 barrierPos(obj.POS.x, obj.POS.y, obj.POS.z);
                if (IsZeroVec3(barrierPos) || !IsFiniteVec3(barrierPos))
                    continue;

                PreparedBarrier baked{};
                baked.center = barrierPos;
                if (spec.radius > 0.0f) {
                    baked.isSphere = true;
                    baked.radiusSq = spec.radius * spec.radius;
                } else {
                    const auto normal = ResolveOrientedBarrierNormal(
                        obj, barrierPos, local, entities, spec.ownerHero, spec.maxOwnerDistance);
                    if (!normal)
                        continue;
                    const Vector3 cross(-normal->Z, 0.0f, normal->X);
                    const float crossLen = std::sqrt(DotVec3(cross, cross));
                    if (crossLen < 0.5f)
                        continue;
                    baked.isSphere = false;
                    baked.axisX = Vector3(cross.X / crossLen, 0.0f, cross.Z / crossLen);
                    baked.normal = *normal;
                    baked.halfExtents = spec.halfExtents;
                }

                if (count_ < kMaxBarriers) {
                    barriers_[count_++] = baked;
                } else {
                    overflowed_ = true;
                    overflowStartIndex_ = idx;
                    break;
                }
            }
        }

        size_t Count() const noexcept { return count_; }
        bool Empty() const noexcept { return count_ == 0 && !overflowed_; }
        bool Overflowed() const noexcept { return overflowed_; }

        bool IsSegmentBlocked(const Vector3& origin, const Vector3& targetPoint) const noexcept
        {
            if (count_ == 0 && !overflowed_)
                return false;
            if (IsZeroVec3(origin) || IsZeroVec3(targetPoint) ||
                !IsFiniteVec3(origin) || !IsFiniteVec3(targetPoint)) {
                return false;
            }
            const Vector3 delta = targetPoint - origin;
            const float lenSq = DotVec3(delta, delta);
            if (lenSq < 1e-6f)
                return false;

            for (size_t i = 0; i < count_; ++i) {
                const PreparedBarrier& b = barriers_[i];
                if (b.isSphere) {
                    const Vector3 start = origin - b.center;
                    const float startSq = DotVec3(start, start);
                    if (b.radiusSq >= startSq)
                        continue;
                    const float proj = 2.0f * DotVec3(delta, start);
                    const float disc = proj * proj - 4.0f * lenSq * (startSq - b.radiusSq);
                    if (disc < 0.0f)
                        continue;
                    const float t = (-proj - std::sqrt(disc)) / (2.0f * lenSq);
                    if (t > 0.02f && t < 0.98000002f)
                        return true;
                } else {
                    if (!(DotVec3(b.normal, delta) < 0.0f))
                        continue;
                    const Vector3 start = origin - b.center;
                    float entry = 0.0f;
                    float exit = 1.0f;
                    const auto testSlab = [&](float s, float d, float ext) noexcept -> bool {
                        if (std::abs(d) >= 1e-5f) {
                            float low = (-ext - s) / d;
                            float high = (ext - s) / d;
                            if (low > high)
                                std::swap(low, high);
                            entry = (std::fmax)(low, entry);
                            exit = (std::fmin)(high, exit);
                            return entry <= exit;
                        }
                        return std::abs(s) <= ext;
                    };
                    if (!testSlab(DotVec3(b.axisX, start), DotVec3(b.axisX, delta), b.halfExtents.X))
                        continue;
                    if (!testSlab(start.Y, delta.Y, b.halfExtents.Y))
                        continue;
                    if (!testSlab(DotVec3(b.normal, start), DotVec3(b.normal, delta), b.halfExtents.Z))
                        continue;
                    if (exit >= 0.02f && entry <= 0.98000002f)
                        return true;
                }
            }

            if (overflowed_ && fallbackLocal_ && fallbackEntities_ && fallbackDynamic_) {
                constexpr uint32_t kMaxBarrierAgeMs = 250u;
                for (size_t idx = overflowStartIndex_; idx < fallbackDynamic_->size(); ++idx) {
                    const auto& obj = (*fallbackDynamic_)[idx];
                    if (obj.entityid == 0)
                        continue;
                    if (fallbackSceneGeneration_ != 0 && obj.scene_generation != 0 &&
                        obj.scene_generation != fallbackSceneGeneration_) {
                        continue;
                    }
                    if (fallbackNowTick_ != 0 && obj.position_tick_ms != 0 &&
                        static_cast<uint32_t>(fallbackNowTick_ - obj.position_tick_ms) > kMaxBarrierAgeMs) {
                        continue;
                    }
                    if (obj.health_known && obj.health_max > 1.0f && obj.health <= 0.0f)
                        continue;
                    if (obj.team_known && fallbackLocal_->team_known &&
                        !IsDeathmatchTeamKey(obj.team_key) &&
                        !IsDeathmatchTeamKey(fallbackLocal_->team_key) &&
                        obj.team_key == fallbackLocal_->team_key) {
                        continue;
                    }
                    Spec spec{};
                    if (!LookupBarrierSpec(obj.entityid, spec))
                        continue;
                    const Vector3 barrierPos(obj.POS.x, obj.POS.y, obj.POS.z);
                    if (IsZeroVec3(barrierPos) || !IsFiniteVec3(barrierPos))
                        continue;
                    if (spec.radius > 0.0f) {
                        if (SegmentIntersectsSphereBarrier(origin, delta, barrierPos, spec.radius))
                            return true;
                        continue;
                    }
                    const auto normal = ResolveOrientedBarrierNormal(
                        obj, barrierPos, *fallbackLocal_, *fallbackEntities_,
                        spec.ownerHero, spec.maxOwnerDistance);
                    if (normal && SegmentIntersectsOrientedBarrier(
                            origin, delta, barrierPos, *normal, spec.halfExtents)) {
                        return true;
                    }
                }
            }
            return false;
        }

    private:
        std::array<PreparedBarrier, kMaxBarriers> barriers_{};
        size_t count_ = 0;
        bool overflowed_ = false;
        size_t overflowStartIndex_ = 0;
        const c_entity* fallbackLocal_ = nullptr;
        const std::vector<c_entity>* fallbackEntities_ = nullptr;
        const std::vector<hpanddy>* fallbackDynamic_ = nullptr;
        uint32_t fallbackNowTick_ = 0;
        uint64_t fallbackSceneGeneration_ = 0;
    };

    inline bool IsSegmentBlockedByEnemyBarrier(
        const Vector3& origin,
        const Vector3& targetPoint,
        const c_entity& local,
        const std::vector<c_entity>& entities,
        const std::vector<hpanddy>& dynamicObjects,
        uint32_t nowTick,
        uint64_t sceneGeneration) noexcept
    {
        if (dynamicObjects.empty())
            return false;
        if (IsZeroVec3(origin) || IsZeroVec3(targetPoint) ||
            !IsFiniteVec3(origin) || !IsFiniteVec3(targetPoint)) {
            return false;
        }
        const Vector3 delta = targetPoint - origin;
        if (DotVec3(delta, delta) < 1e-6f)
            return false;

        constexpr uint32_t kMaxBarrierAgeMs = 250u;
        for (const auto& obj : dynamicObjects) {
            if (obj.entityid == 0)
                continue;
            if (sceneGeneration != 0 && obj.scene_generation != 0 &&
                obj.scene_generation != sceneGeneration) {
                continue;
            }
            if (nowTick != 0 && obj.position_tick_ms != 0 &&
                static_cast<uint32_t>(nowTick - obj.position_tick_ms) > kMaxBarrierAgeMs) {
                continue;
            }
            if (obj.health_known && obj.health_max > 1.0f && obj.health <= 0.0f)
                continue;
            // Friendly barriers never block allied shots or healing.
            if (obj.team_known && local.team_known &&
                !IsDeathmatchTeamKey(obj.team_key) &&
                !IsDeathmatchTeamKey(local.team_key) &&
                obj.team_key == local.team_key) {
                continue;
            }

            Spec spec{};
            if (!LookupBarrierSpec(obj.entityid, spec))
                continue;

            const Vector3 barrierPos(obj.POS.x, obj.POS.y, obj.POS.z);
            if (IsZeroVec3(barrierPos) || !IsFiniteVec3(barrierPos))
                continue;

            if (spec.radius > 0.0f) {
                if (SegmentIntersectsSphereBarrier(origin, delta, barrierPos, spec.radius))
                    return true;
                continue;
            }

            const auto normal = ResolveOrientedBarrierNormal(
                obj, barrierPos, local, entities, spec.ownerHero, spec.maxOwnerDistance);
            if (!normal)
                continue;
            if (SegmentIntersectsOrientedBarrier(origin, delta, barrierPos, *normal, spec.halfExtents))
                return true;
        }
        return false;
    }

} // namespace OW::BarrierGeometry
