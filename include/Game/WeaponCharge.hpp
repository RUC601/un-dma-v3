#pragma once
#include "Game/Decrypt.hpp"
#include "Game/Entity.hpp"

namespace OW {
inline float WeaponChargePercentFromSample(bool available, float value, float maxPercent = 100.f) {
    if (!available || !std::isfinite(value) || value < 0.f)
        return -1.f;
    const float maxFraction = (std::isfinite(maxPercent) && maxPercent > 0.f) ? (maxPercent / 100.f) : 1.0f;
    if (value <= maxFraction + 0.001f)
        return (std::min)(value * 100.f, maxPercent);
    return -1.f;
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
    const auto& sig = local.hero_skill_signals;
    if (!sig.weaponChargeKnown || !sig.weaponChargeTick ||
        static_cast<uint32_t>(GetTickCount() - sig.weaponChargeTick) > 500u)
        return -1.f;
    return WeaponChargePercentFromSample(true, sig.weaponCharge, 100.f);
}

inline float ReadHanzoChargePercent(const c_entity& local, int action) {
    if (local.HeroID != eHero::HERO_HANJO || action != 0)
        return -1.f;
    // Storm Arrows (E) fires full-strength arrows equivalent to 100% bow charge.
    if (local.skill2act)
        return 100.f;
    const auto& sig = local.hero_skill_signals;
    if (!sig.weaponChargeKnown || !sig.weaponChargeTick ||
        static_cast<uint32_t>(GetTickCount() - sig.weaponChargeTick) > 500u)
        return -1.f;
    return WeaponChargePercentFromSample(true, sig.weaponCharge, 100.f);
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
    return -1.f;
}
}
