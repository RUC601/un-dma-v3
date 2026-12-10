#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include "Game/Decrypt.hpp"
#include "Game/Entity.hpp"
#include "Game/PredictionProfile.hpp"

namespace OW {
inline float WeaponChargePercentFromSample(bool available, float value, float maxPercent = 100.f) {
    if (!available || !std::isfinite(value) || value < 0.f)
        return -1.f;
    const float maxFraction = (std::isfinite(maxPercent) && maxPercent > 0.f) ? (maxPercent / 100.f) : 1.0f;
    if (value <= maxFraction + 0.001f)
        return (std::min)(value * 100.f, maxPercent);
    return -1.f;
}

inline float ReadUnifiedChargePercent(const c_entity& local, float maxPercent = 100.f) {
    const auto& sig = local.hero_skill_signals;
    if (!sig.weaponChargeKnown || !sig.weaponChargeTick ||
        static_cast<uint32_t>(GetTickCount() - sig.weaponChargeTick) > 500u)
        return -1.f;
    return WeaponChargePercentFromSample(true, sig.weaponCharge, maxPercent);
}

inline float ReadSojournRailChargePercent(const c_entity& local, int action) {
    if (local.HeroID != eHero::HERO_SOJOURN || action != 1)
        return -1.f;
    const auto& sig = local.hero_skill_signals;
    const uint32_t now = GetTickCount();
    const bool useUnified = sig.weaponChargeKnown && sig.weaponChargeTick != 0 &&
        static_cast<uint32_t>(now - sig.weaponChargeTick) <= 500u;
    const bool useLegacy = !useUnified && sig.sojournRailChargeKnown && sig.sojournRailChargeTick != 0 &&
        static_cast<uint32_t>(now - sig.sojournRailChargeTick) <= 500u;
    if (!useUnified && !useLegacy)
        return -1.f;
    const float maxSource = useUnified ? sig.weaponChargeMax : sig.sojournRailMaxCharge;
    const float maxCap = (std::isfinite(maxSource) && maxSource >= 100.f) ? maxSource : 100.f;
    const float raw = useUnified ? sig.weaponCharge : sig.sojournRailCharge;
    if (!std::isfinite(raw) || raw < 0.f || raw > 1.6f)
        return -1.f;
    return (std::min)(raw * 100.f, maxCap);
}

inline float ReadWidowmakerChargePercent(const c_entity& local) {
    if (local.HeroID != eHero::HERO_WIDOWMAKER)
        return -1.f;
    return ReadUnifiedChargePercent(local, 100.f);
}

inline float ReadHanzoChargePercent(const c_entity& local, int action) {
    if (local.HeroID != eHero::HERO_HANJO || action != 0)
        return -1.f;
    // Storm Arrows (E) fires full-strength arrows equivalent to 100% bow charge.
    if (local.skill2act)
        return 100.f;
    return ReadUnifiedChargePercent(local, 100.f);
}

inline bool TryReadCachedLocalAmmo(const c_entity& local, int& outAmmo) {
    outAmmo = -1;
    const auto& sig = local.hero_skill_signals;
    if (!sig.localAmmoKnown || !sig.localAmmoTick ||
        static_cast<uint32_t>(GetTickCount() - sig.localAmmoTick) > 500u)
        return false;
    outAmmo = sig.localAmmo;
    return true;
}

inline bool HeroSupportsWeaponCharge(uint64_t heroId, int action) {
    if (heroId == eHero::HERO_HANJO) return action == 0;
    if (heroId == eHero::HERO_WIDOWMAKER) return action == 2;
    if (heroId == eHero::HERO_SOJOURN) return action == 1;
    if (heroId == eHero::HERO_ILLARI) return action == 0;
    return false;
}

// Broader set of charge-enabled weapons eligible for Tracking activation charge gating
// (Hanzo Storm Bow, Doomfist Rocket Punch, Orisa Energy Javelin, Widowmaker ADS,
//  Illari Solar Rifle, Sojourn Railgun Alt).
inline bool HeroSupportsTrackingChargeGate(uint64_t heroId, int action) noexcept {
    if (HeroSupportsWeaponCharge(heroId, action)) return true;
    if (heroId == eHero::HERO_DOOMFIST) return action == 1;
    if (heroId == eHero::HERO_ORISA) return action == 1;
    if (heroId == eHero::HERO_ILLARI) return action == 0;
    return false;
}

inline float WeaponChargeSliderMax(uint64_t heroId) {
    return heroId == eHero::HERO_SOJOURN ? 150.f : 100.f;
}

inline bool WeaponChargeWithinRange(float chargePercent, float minCharge, float maxCharge, float heroMaxCap = 100.f) {
    if (!std::isfinite(chargePercent) || chargePercent < 0.f)
        return false;
    if (minCharge > 0.f && chargePercent + 0.01f < minCharge)
        return false;
    if (maxCharge > 0.f && maxCharge < heroMaxCap - 0.01f && chargePercent > maxCharge + 0.01f)
        return false;
    return true;
}

// Weapon telemetry only. The behavior configuration decides press versus release.
inline float ReadWeaponChargePercent(const c_entity& local, int action) {
    if (local.HeroID == eHero::HERO_SOJOURN)
        return ReadSojournRailChargePercent(local, action);
    if (local.HeroID == eHero::HERO_WIDOWMAKER)
        return action == 2 ? ReadWidowmakerChargePercent(local) : -1.f;
    if (local.HeroID == eHero::HERO_HANJO)
        return ReadHanzoChargePercent(local, action);
    if (local.HeroID == eHero::HERO_ILLARI)
        return action == 0 ? ReadUnifiedChargePercent(local, 100.f) : -1.f;
    if (local.HeroID == eHero::HERO_DOOMFIST)
        return action == 1 ? ReadUnifiedChargePercent(local, 100.f) : -1.f;
    if (local.HeroID == eHero::HERO_ORISA)
        return action == 1 ? ReadUnifiedChargePercent(local, 100.f) : -1.f;
    return -1.f;
}

// Computes live charge-interpolated muzzle velocity for charged projectile weapons
// (e.g. Hanzo Storm Bow 25..110 m/s, Orisa Energy Javelin 70..140 m/s).
// Falls back to spec.projectileSpeed when live telemetry is unavailable and no fallback
// fraction is provided so existing non-charge / unmocked prediction paths stay invariant.
inline float ResolveDynamicChargeProjectileSpeed(const ProjectileSpec& spec,
                                                 float liveChargePercent,
                                                 float fallbackChargeFraction = -1.0f) noexcept {
    if (spec.chargeMaxSpeed > spec.chargeMinSpeed && spec.chargeMinSpeed > 0.0f) {
        if (std::isfinite(liveChargePercent) && liveChargePercent >= 0.0f) {
            const float t = std::clamp(liveChargePercent / 100.0f, 0.0f, 1.0f);
            return spec.chargeMinSpeed + (spec.chargeMaxSpeed - spec.chargeMinSpeed) * t;
        }
        if (std::isfinite(fallbackChargeFraction) && fallbackChargeFraction >= 0.0f) {
            const float t = std::clamp(fallbackChargeFraction, 0.0f, 1.0f);
            return spec.chargeMinSpeed + (spec.chargeMaxSpeed - spec.chargeMinSpeed) * t;
        }
    }
    return spec.projectileSpeed;
}

// Pure deterministic Tracking activation charge gate.
// Invariant: strictly read-only toward user physical keys; NEVER requests or emits key release/cancel
// on target dropout or Degraded telemetry.
struct TrackingChargeGateState {
    bool wasUnlocked = false;
    bool activeSession = false;
    uint64_t holdStartedMs = 0;

    void Reset() noexcept {
        wasUnlocked = false;
        activeSession = false;
        holdStartedMs = 0;
    }
};

struct TrackingChargeGateDecision {
    bool gateConfigured = false;
    bool allowed = true;
    bool justUnlocked = false;
    bool usedFallback = false;
    bool degradedTelemetry = false;
    float liveChargePercent = -1.0f;
    float holdElapsedMs = 0.0f;
};

inline TrackingChargeGateDecision EvaluateTrackingChargeGate(
    TrackingChargeGateState& state,
    uint64_t heroId,
    int attackAction,
    float liveChargePercent,
    float minChargePercent,
    float fallbackMs,
    uint64_t nowMs) noexcept {
    TrackingChargeGateDecision out{};
    const float safeMinCharge = std::isfinite(minChargePercent) ? (std::max)(0.0f, minChargePercent) : 0.0f;
    const float safeFallbackMs = std::isfinite(fallbackMs) ? (std::max)(0.0f, fallbackMs) : 0.0f;
    const bool heroSupports = HeroSupportsTrackingChargeGate(heroId, attackAction);
    const bool configured = (safeMinCharge > 0.0f) && (heroSupports || safeFallbackMs > 0.0f);
    out.gateConfigured = configured;
    out.liveChargePercent = liveChargePercent;

    if (!configured) {
        state.wasUnlocked = true;
        out.allowed = true;
        return out;
    }

    if (!state.activeSession) {
        state.activeSession = true;
        state.holdStartedMs = nowMs;
        state.wasUnlocked = false;
    }
    out.holdElapsedMs = (nowMs >= state.holdStartedMs)
        ? static_cast<float>(nowMs - state.holdStartedMs)
        : 0.0f;

    bool passed = false;
    if (std::isfinite(liveChargePercent) && liveChargePercent >= 0.0f) {
        passed = (liveChargePercent + 0.01f) >= safeMinCharge;
    } else {
        out.degradedTelemetry = true;
        if (safeFallbackMs > 0.0f && out.holdElapsedMs >= safeFallbackMs) {
            passed = true;
            out.usedFallback = true;
        }
    }

    out.allowed = passed;
    out.justUnlocked = (!state.wasUnlocked && passed);
    state.wasUnlocked = passed;
    return out;
}
}
