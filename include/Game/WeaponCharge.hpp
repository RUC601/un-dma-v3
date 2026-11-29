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
    if (local.HeroID != eHero::HERO_SOJOURN || action != 1 ||
        !local.hero_skill_signals.sojournRailChargeKnown ||
        !local.hero_skill_signals.sojournRailChargeTick ||
        static_cast<uint32_t>(GetTickCount() - local.hero_skill_signals.sojournRailChargeTick) > 250)
        return -1.f;
    const float maxCap = (std::isfinite(local.hero_skill_signals.sojournRailMaxCharge) &&
                          local.hero_skill_signals.sojournRailMaxCharge >= 100.f)
        ? local.hero_skill_signals.sojournRailMaxCharge : 100.f;
    const float raw = local.hero_skill_signals.sojournRailCharge;
    if (!std::isfinite(raw) || raw < 0.f || raw > 1.6f)
        return -1.f;
    return (std::min)(raw * 100.f, maxCap);
}

inline float ReadWidowmakerChargePercent(const c_entity& local) {
    if (local.HeroID != eHero::HERO_WIDOWMAKER || !local.SkillBase)
        return -1.f;
    float value = -1.f;
    bool ok = TryReadSkillTypedValue(local.SkillBase + 0x40, 0xB, 0x2567, value);
    if (!ok)
        ok = TryReadUlt(local.SkillBase + 0x40, 0xB, 0x2567, value);
    return WeaponChargePercentFromSample(ok, value, 100.f);
}

inline float ReadHanzoChargePercent(const c_entity& local, int action) {
    if (local.HeroID != eHero::HERO_HANJO || action != 0)
        return -1.f;
    // Storm Arrows (E) fires full-strength arrows equivalent to 100% bow charge.
    if (local.skill2act)
        return 100.f;
    if (!local.SkillBase)
        return -1.f;
    float value = -1.f;
    bool ok = TryReadSkillTypedValue(local.SkillBase + 0x40, 0xB, 0x2A5, value);
    if (!ok)
        ok = TryReadUlt(local.SkillBase + 0x40, 0xB, 0x2A5, value);
    return WeaponChargePercentFromSample(ok, value, 100.f);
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
