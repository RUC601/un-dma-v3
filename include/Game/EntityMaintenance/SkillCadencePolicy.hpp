#pragma once

#include "Game/Structs.hpp"
#include "Game/SkillConditions.hpp"

#include <Windows.h>
#include <cstdint>

namespace OW::EntityMaintenance {

// Explicit enemy/ally skill & ultimate polling cadence policy.
//
// HARD INVARIANT:
//   ALL 3 skill slots (slot 0 = ability 1 active, slot 1 = ability 2 active, slot 2 = ultimate)
//   are ALWAYS read for every entity with a valid SkillBase. No skill slot is ever skipped.
//
// Combat-critical heroes whose active abilities directly gate targeting, invulnerability,
// deflection, projectile absorption, blocking, or stealth MUST stay on fast 50ms cadence:
//   - Deflect / Block / Absorption: Genji (Deflect, Target.hpp:4319/4771), Zarya (Bubble),
//     D.Va (Defense Matrix), Sigma (Kinetic Grasp), Doomfist (Power Block),
//     Hazard (Spike Guard), Ramattra (Nemesis Block), Orisa (Fortify/Javelin Spin)
//   - Invulnerable / Untargetable / Immortality: Reaper (Wraith Form), Mei (Cryo-Freeze),
//     Moira (Fade), Tracer (Recall), Kiriko (Protection Suzu), Baptiste (Immortality Field),
//     Venture (Burrow), Zenyatta (Transcendence, Target.hpp:4794)
//   - Stealth: Sombra (Translocator / Stealth, EntityReader.cpp:3175)
//   - Threat / Alert / Local skill automation: SkillConditions::ObservationNeeds::Fast(),
//     V2::Alerts::ObserveSkillHero(), V2::Alerts::ObserveUltimateHero().
//
// Truly non-monitored heroes (standard HUD/cooldown/ultimate display only) use a relaxed
// 250ms cadence (or 300ms when ult HUD is disabled) to cut steady-state EntityDecrypt DMA
// without skipping any skill slot.
struct SkillCadencePolicy {
    static constexpr DWORD kFastSkillIntervalMs = 50u;
    static constexpr DWORD kStandardUltDisplayIntervalMs = 250u;
    static constexpr DWORD kIdleSkillIntervalMs = 300u;

    static constexpr bool IsCombatCriticalEnemyHero(uint64_t heroId) noexcept {
        switch (heroId) {
        case OW::eHero::HERO_GENJI:       // Deflect
        case OW::eHero::HERO_SOMBRA:      // Translocator / Stealth
        case OW::eHero::HERO_REAPER:      // Wraith Form
        case OW::eHero::HERO_MEI:         // Cryo-Freeze
        case OW::eHero::HERO_MOIRA:       // Fade
        case OW::eHero::HERO_TRACER:      // Recall
        case OW::eHero::HERO_ZARYA:       // Particle / Projected Barrier
        case OW::eHero::HERO_KIRIKO:      // Protection Suzu
        case OW::eHero::HERO_BAPTISTE:    // Immortality Field
        case OW::eHero::HERO_SIGMA:       // Kinetic Grasp
        case OW::eHero::HERO_DVA:         // Defense Matrix
        case OW::eHero::HERO_DOOMFIST:    // Power Block
        case OW::eHero::HERO_HAZARD:      // Spike Guard
        case OW::eHero::HERO_RAMATTRA:    // Nemesis Block
        case OW::eHero::HERO_VENTURE:     // Burrow
        case OW::eHero::HERO_ORISA:       // Fortify / Javelin Spin
        case OW::eHero::HERO_ZENYATTA:    // Transcendence
        case OW::eHero::HERO_ANRAN:       // Dancing Blaze (invulnerable/defensive)
            return true;
        default:
            return false;
        }
    }

    static constexpr bool RequiresFastActiveSkillCadence(
        uint64_t heroId,
        bool isEnemy,
        bool isLocal,
        bool fastSkillObservationNeed,
        bool alertSkillHero) noexcept
    {
        if (isLocal || fastSkillObservationNeed || alertSkillHero)
            return true;
        return isEnemy && IsCombatCriticalEnemyHero(heroId);
    }

    static constexpr bool RequiresFastUltimateCadence(
        uint64_t heroId,
        bool isEnemy,
        bool alertUltimateHero) noexcept
    {
        if (alertUltimateHero)
            return true;
        // Zenyatta Transcendence (ultimate == 0 vs ready) is checked by Target.hpp:4794.
        return isEnemy && heroId == OW::eHero::HERO_ZENYATTA;
    }

    // Returns the polling interval in ms for a specific slot (0 = skill1, 1 = skill2, 2 = ultimate).
    // Always returns a positive finite interval; never skips any slot.
    static constexpr DWORD IntervalForSlotMs(
        size_t slot,
        uint64_t heroId,
        bool isEnemy,
        bool isLocal,
        bool fastSkillObservationNeed,
        bool alertSkillHero,
        bool alertUltimateHero,
        bool ultHudEnabled) noexcept
    {
        if (slot == 2) {
            if (RequiresFastUltimateCadence(heroId, isEnemy, alertUltimateHero))
                return kFastSkillIntervalMs;
            return ultHudEnabled ? kStandardUltDisplayIntervalMs : kIdleSkillIntervalMs;
        }
        if (RequiresFastActiveSkillCadence(heroId, isEnemy, isLocal, fastSkillObservationNeed, alertSkillHero))
            return kFastSkillIntervalMs;
        return ultHudEnabled ? kStandardUltDisplayIntervalMs : kIdleSkillIntervalMs;
    }
};

} // namespace OW::EntityMaintenance
