#include "Game/WeaponSpec.hpp"

#include <algorithm>
#include <array>
#include <string_view>

#include "Game/DoomfistPunch.hpp"
#include "Game/HeroPerkRuntime.hpp"
#include "Game/HeroSkills.hpp"
#include "Game/ProjectilePhysics.hpp"
#include "Game/Structs.hpp"
#include "Utils/InputLabels.hpp"
#include "Utils/Config.hpp"

namespace OW {
namespace {

using AC = AimClass;
using AB = AimBehaviorType;
using FP = FirePolicyType;

constexpr std::string_view kReviewSource =
    "un-dma-research/weapon_backend_mapping_review_0530_zh.md";
constexpr std::string_view kWikiBase = "https://overwatch.fandom.com/wiki/";
constexpr std::string_view kTemporaryProjectileFallbackNote =
    "Radius source: research/weapon-data-sources-20261104/legacy-v2-data; live validation pending.";

constexpr ProjectileSpec Hitscan(float radius)
{
    return ProjectileSpec{ false, 0.0f, false, radius, 0.0f, 0.0f, true };
}

constexpr ProjectileSpec Projectile(float speed, float radius, bool gravity = false)
{
    return ProjectileSpec{ true, speed, gravity, radius, 0.0f, 0.0f, true };
}

constexpr ProjectileSpec ChargedProjectile(float minSpeed, float maxSpeed, float radius, bool gravity = false)
{
    return ProjectileSpec{ true, maxSpeed, gravity, radius, minSpeed, maxSpeed, true };
}

constexpr FirePolicy Policy(FP type)
{
    return FirePolicy{ type, 0.0f, 0.0f, 0.0f, 100.0f };
}

PredictionProfile EffectivePredictionProfile(PredictionProfile profile, const WeaponSpec& weapon)
{
    profile.heroId = weapon.heroId;
    profile.actionId = weapon.action;
    if (UsesInstantHitRadiusDefault(weapon.aimClass) && !profile.projectile.enabledByDefault) {
        const float storedRadius = profile.projectile.projectileRadius;
        // Older configs materialized the common radius. Preserve other positive values.
        const bool inherits = profile.inheritInstantHitRadius.value_or(
            storedRadius <= 0.0f || std::fabs(storedRadius - kDefaultInstantHitRadius) < 0.00001f);
        profile.inheritInstantHitRadius = inherits;
        if (inherits) profile.projectile.projectileRadius = Config::instantHitDefaultRadius;
    } else {
        profile.inheritInstantHitRadius.reset();
    }
    return profile;
}

constexpr WeaponControlSpec Control(int generatedFireButton = kWeaponControlUseActionButton,
                                    int trackingHoldButton = kWeaponControlUseActionButton,
                                    int stanceHoldButton = kWeaponControlNoButton)
{
    return WeaponControlSpec{ generatedFireButton, trackingHoldButton, stanceHoldButton };
}

constexpr WeaponSpec W(uint64_t heroId,
                       std::string_view heroName,
                       std::string_view weaponId,
                       std::string_view weaponName,
                       int action,
                       int order,
                       AC aimClass,
                       ProjectileSpec projectile,
                       AB behavior,
                       FP firePolicy,
                       float confidence = 0.75f,
                       std::string_view note = kReviewSource,
                       RuntimeVariantRequirement variantRequirement = RuntimeVariantRequirement::None,
                       std::string_view variantId = {},
                       std::string_view replacesWeaponId = {},
                       WeaponControlSpec control = {})
{
    if (const auto* physics = FindProjectilePhysicsProfile(weaponId)) {
        projectile.gravityAcceleration = physics->gravityAcceleration;
        projectile.gravity = physics->gravityAcceleration > 0.0f;
        projectile.launchDirectionUpBias = physics->launchDirectionUpBias;
        projectile.castDelayMs = physics->castDelayMs;
    }
    return WeaponSpec{
        heroId,
        heroName,
        weaponId,
        weaponName,
        action,
        order,
        aimClass,
        projectile,
        Policy(firePolicy),
        behavior,
        variantRequirement,
        variantId,
        replacesWeaponId,
        control,
        kWikiBase,
        note,
        confidence
    };
}

constexpr std::array<WeaponSpec, 89> kWeaponSpecs = {
    W(eHero::HERO_REAPER, "Reaper", "reaper_hellfire_shotguns", "Hellfire Shotguns", 0, 1, AC::Shotgun, Hitscan(0.04f), AB::FlickClamp, FP::TapOnHitWindow),
    W(eHero::HERO_TRACER, "Tracer", "tracer_pulse_pistols", "Pulse Pistols", 0, 1, AC::HitscanAuto, Hitscan(0.04f), AB::Tracking, FP::HoldWhileTracking),
    W(eHero::HERO_MERCY, "Mercy", "mercy_caduceus_staff_heal", "Caduceus Staff", 0, 1, AC::Targeted, Hitscan(0.0f), AB::Tracking, FP::ManualOnly),
    W(eHero::HERO_MERCY, "Mercy", "mercy_caduceus_staff_damage", "Caduceus Staff Damage Boost", 1, 2, AC::Targeted, Hitscan(0.0f), AB::Tracking, FP::ManualOnly),
    W(eHero::HERO_MERCY, "Mercy", "mercy_caduceus_blaster", "Caduceus Blaster", 0, 3, AC::ProjectileAuto, Projectile(50.0f, 0.275f), AB::Tracking, FP::HoldWhileTracking),
    W(eHero::HERO_HANJO, "Hanzo", "hanzo_storm_bow", "Storm Bow", 0, 1, AC::ProjectileSingle, ChargedProjectile(25.0f, 110.0f, 0.125f, true), AB::FlickDelay, FP::ChargeRelease),
    W(eHero::HERO_TORBJORN, "Torbjorn", "torbjorn_rivet_gun", "Rivet Gun", 0, 1, AC::ProjectileSingle, Projectile(70.0f, 0.18f, true), AB::FlickDelay, FP::ReleaseAfterDelay),
    W(eHero::HERO_TORBJORN, "Torbjorn", "torbjorn_rivet_gun_alt", "Rivet Gun Alt Fire", 1, 2, AC::Shotgun, Projectile(120.0f, 0.05f), AB::FlickClamp, FP::TapOnHitWindow),
    W(eHero::HERO_TORBJORN, "Torbjorn", "torbjorn_forge_hammer", "Forge Hammer", 0, 3, AC::Melee, Hitscan(0.0f), AB::FlickClamp, FP::TapOnHitWindow),
    W(eHero::HERO_REINHARDT, "Reinhardt", "reinhardt_rocket_hammer", "Rocket Hammer", 0, 1, AC::Melee, Hitscan(0.0f), AB::FlickClamp, FP::TapOnHitWindow),
    W(eHero::HERO_PHARAH, "Pharah", "pharah_rocket_launcher", "Rocket Launcher", 0, 1, AC::ProjectileExplosive, Projectile(40.0f, 0.325f), AB::FlickDelay, FP::ReleaseAfterDelay),
    W(eHero::HERO_WINSTON, "Winston", "winston_tesla_cannon", "Tesla Cannon", 0, 1, AC::Beam, Hitscan(0.0f), AB::Tracking, FP::HoldWhileTracking),
    W(eHero::HERO_WINSTON, "Winston", "winston_tesla_cannon_alt", "Tesla Cannon Alt Fire", 1, 2, AC::Beam, Projectile(0.0f, 0.33f, true), AB::Tracking, FP::HoldWhileTracking),
    W(eHero::HERO_WIDOWMAKER, "Widowmaker", "widowmaker_widows_kiss_hip", "Widow's Kiss", 0, 1, AC::HitscanAuto, Hitscan(0.07f), AB::Tracking, FP::HoldWhileTracking),
    W(eHero::HERO_WIDOWMAKER, "Widowmaker", "widowmaker_widows_kiss_ads", "Widow's Kiss ADS", 2, 2, AC::HitscanSingle, Hitscan(0.0f), AB::Flick, FP::TapOnHitWindow),
    W(eHero::HERO_BASTION, "Bastion", "bastion_recon", "Configuration: Recon", 0, 1, AC::HitscanAuto, Hitscan(0.07f), AB::Tracking, FP::HoldWhileTracking),
    W(eHero::HERO_BASTION, "Bastion", "bastion_assault", "Configuration: Assault", 0, 2, AC::HitscanAuto, Hitscan(0.04f), AB::Tracking, FP::HoldWhileTracking),
    W(eHero::HERO_SYMMETRA, "Symmetra", "symmetra_photon_projector", "Photon Projector", 0, 1, AC::Beam, Hitscan(0.25f), AB::Tracking, FP::HoldWhileTracking),
    W(eHero::HERO_SYMMETRA, "Symmetra", "symmetra_photon_projector_alt", "Photon Projector Alt Fire", 1, 2, AC::ProjectileExplosive, Projectile(50.0f, 0.475f), AB::FlickDelay, FP::ChargeRelease),
    W(eHero::HERO_ZENYATTA, "Zenyatta", "zenyatta_orb_of_destruction", "Orb of Destruction", 0, 1, AC::ProjectileSingle, Projectile(90.0f, 0.225f), AB::FlickDelay, FP::ReleaseAfterDelay),
    W(eHero::HERO_ZENYATTA, "Zenyatta", "zenyatta_orb_of_destruction_alt", "Orb of Destruction Alt Fire", 1, 2, AC::ProjectileSingle, Projectile(90.0f, 0.225f), AB::FlickDelay, FP::ReleaseAfterDelay),
    W(eHero::HERO_GENJI, "Genji", "genji_shuriken", "Shuriken", 0, 1, AC::ProjectileSingle, Projectile(75.0f, 0.125f), AB::FlickDelay, FP::ReleaseAfterDelay, 0.85f, "Overwatch Wiki Projectile table, checked 2026-05-30."),
    W(eHero::HERO_GENJI, "Genji", "genji_shuriken_alt", "Shuriken Alt Fire", 1, 2, AC::ProjectileSingle, Projectile(75.0f, 0.125f, true), AB::FlickDelay, FP::ReleaseAfterDelay, 0.85f, "Overwatch Wiki Projectile table, checked 2026-05-30."),
    W(eHero::HERO_ROADHOG, "Roadhog", "roadhog_scrap_gun", "Scrap Gun", 0, 1, AC::Shotgun, Projectile(80.0f, 0.05f), AB::FlickClamp, FP::TapOnHitWindow),
    W(eHero::HERO_ROADHOG, "Roadhog", "roadhog_scrap_gun_alt", "Scrap Gun Alt Fire", 1, 2, AC::Shotgun, Projectile(80.0f, 0.07f), AB::FlickClamp, FP::TapOnHitWindow),
    W(eHero::HERO_MCCREE, "Cassidy", "cassidy_peacekeeper", "Peacekeeper", 0, 1, AC::HitscanSingle, Hitscan(0.07f), AB::Flick, FP::TapOnHitWindow),
    W(eHero::HERO_MCCREE, "Cassidy", "cassidy_fan_the_hammer", "Fan the Hammer", 1, 2, AC::HitscanAuto, Hitscan(0.07f), AB::Tracking, FP::HoldWhileTracking),
    W(eHero::HERO_MCCREE, "Cassidy", "cassidy_ads_perk", "Peacekeeper ADS Perk", 1, 3, AC::HitscanSingle, Hitscan(0.07f), AB::Tracking, FP::HoldWhileTracking,
      0.50f,
      "Manual perk variant: physical right mouse holds ADS stance; generated fire uses left mouse.",
      RuntimeVariantRequirement::PerkOn,
      "cassidy_ads_perk",
      "cassidy_fan_the_hammer",
      Control(0, 0, 1)),
    W(eHero::HERO_JUNKRAT, "Junkrat", "junkrat_frag_launcher", "Frag Launcher", 0, 1, AC::ProjectileExplosive, Projectile(30.0f, 0.325f, true), AB::FlickDelay, FP::ReleaseAfterDelay),
    W(eHero::HERO_ZARYA, "Zarya", "zarya_particle_cannon", "Particle Cannon", 0, 1, AC::Beam, Hitscan(0.2f), AB::Tracking, FP::HoldWhileTracking),
    W(eHero::HERO_ZARYA, "Zarya", "zarya_particle_cannon_alt", "Particle Cannon Alt Fire", 1, 2, AC::ProjectileExplosive, Projectile(25.0f, 0.32f, true), AB::FlickDelay, FP::ReleaseAfterDelay),
    W(eHero::HERO_SOLDIER76, "Soldier 76", "soldier76_heavy_pulse_rifle", "Heavy Pulse Rifle", 0, 1, AC::HitscanAuto, Hitscan(0.07f), AB::Tracking, FP::HoldWhileTracking),
    W(eHero::HERO_LUCIO, "Lucio", "lucio_sonic_amplifier", "Sonic Amplifier", 0, 1, AC::ProjectileSingle, Projectile(50.0f, 0.22f), AB::FlickDelay, FP::ReleaseAfterDelay),
    W(eHero::HERO_DVA, "DVa", "dva_fusion_cannons", "Fusion Cannons", 0, 1, AC::Shotgun, Hitscan(0.04f), AB::FlickClamp, FP::TapOnHitWindow),
    W(eHero::HERO_DVA, "DVa", "dva_light_gun", "Light Gun", 0, 2, AC::ProjectileAuto, Projectile(50.0f, 0.275f), AB::Tracking, FP::HoldWhileTracking),
    W(eHero::HERO_MEI, "Mei", "mei_endothermic_blaster", "Endothermic Blaster", 0, 1, AC::Beam, Projectile(40.0f, 0.55f), AB::Tracking, FP::HoldWhileTracking),
    W(eHero::HERO_MEI, "Mei", "mei_icicle", "Icicle", 1, 2, AC::ProjectileSingle, Projectile(115.0f, 0.2f), AB::FlickDelay, FP::ReleaseAfterDelay),
    W(eHero::HERO_SOMBRA, "Sombra", "sombra_machine_pistol", "Machine Pistol", 0, 1, AC::HitscanAuto, Hitscan(0.04f), AB::Tracking, FP::HoldWhileTracking),
    W(eHero::HERO_DOOMFIST, "Doomfist", "doomfist_hand_cannon", "Hand Cannon", 0, 1, AC::Shotgun, Projectile(80.0f, 0.05f), AB::FlickClamp, FP::TapOnHitWindow),
    W(eHero::HERO_DOOMFIST, "Doomfist", "doomfist_rocket_punch", "Rocket Punch", 1, 2, AC::Movement, Projectile(DoomfistPunch::kNormalSpeed, 1.0f), AB::Flick, FP::ManualOnly,
      0.80f,
      "OverLab: normal Rocket Punch moves Doomfist at 45 m/s; charge affects travel distance.",
      RuntimeVariantRequirement::None,
      std::string_view{},
      std::string_view{},
      Control(kWeaponControlNoButton, kWeaponControlNoButton)),
    W(eHero::HERO_ANA, "Ana", "ana_biotic_rifle_hip", "Biotic Rifle", 0, 1, AC::ProjectileSingle, Projectile(125.0f, 0.15f), AB::FlickDelay, FP::ReleaseAfterDelay),
    W(eHero::HERO_ANA, "Ana", "ana_biotic_rifle_ads", "Zoom ADS", 2, 2, AC::HitscanSingle, Hitscan(0.07f), AB::Flick, FP::TapOnHitWindow),
    W(eHero::HERO_ORISA, "Orisa", "orisa_augmented_fusion_driver", "Augmented Fusion Driver", 0, 1, AC::ProjectileAuto, Projectile(100.0f, 0.225f), AB::Tracking, FP::HoldWhileTracking),
    W(eHero::HERO_ORISA, "Orisa", "orisa_energy_javelin", "Energy Javelin", 1, 2, AC::ProjectileSingle, ChargedProjectile(70.0f, 140.0f, 0.5f), AB::Flick, FP::ManualOnly,
      0.90f,
      "Local hero catalog: charged Energy Javelin lead model uses 70-140 m/s; aim assist must never emit its button.",
      RuntimeVariantRequirement::None,
      std::string_view{},
      std::string_view{},
      Control(kWeaponControlNoButton, kWeaponControlNoButton)),
    W(eHero::HERO_BRIGITTE, "Brigitte", "brigitte_rocket_flail", "Rocket Flail", 0, 1, AC::Melee, Hitscan(0.0f), AB::FlickClamp, FP::TapOnHitWindow),
    W(eHero::HERO_MOIRA, "Moira", "moira_biotic_grasp_heal", "Biotic Grasp", 0, 1, AC::Beam, Projectile(40.0f, 0.0f, true), AB::Tracking, FP::HoldWhileTracking),
    W(eHero::HERO_MOIRA, "Moira", "moira_biotic_grasp_damage", "Biotic Grasp Alt Fire", 1, 2, AC::Beam, Hitscan(0.0f), AB::Tracking, FP::HoldWhileTracking),
    W(eHero::HERO_WRECKINGBALL, "Wrecking Ball", "wreckingball_quad_cannons", "Quad Cannons", 0, 1, AC::HitscanAuto, Hitscan(0.04f), AB::Tracking, FP::HoldWhileTracking),
    W(eHero::HERO_SOJOURN, "Sojourn", "sojourn_railgun", "Railgun", 0, 1, AC::ProjectileAuto, Projectile(150.0f, 0.175f), AB::Tracking, FP::HoldWhileTracking),
    W(eHero::HERO_SOJOURN, "Sojourn", "sojourn_charged_shot", "Charged Shot", 1, 2, AC::HitscanSingle, Hitscan(0.14f), AB::Flick, FP::TapOnHitWindow),
    W(eHero::HERO_ASHE, "Ashe", "ashe_the_viper_hip", "The Viper", 0, 1, AC::HitscanAuto, Hitscan(0.07f), AB::Tracking, FP::HoldWhileTracking),
    W(eHero::HERO_ASHE, "Ashe", "ashe_take_aim_ads", "Take Aim ADS", 2, 2, AC::HitscanSingle, Hitscan(0.07f), AB::Flick, FP::TapOnHitWindow),
    W(eHero::HERO_ECHO, "Echo", "echo_tri_shot", "Tri-Shot", 0, 1, AC::ProjectileSingle, Projectile(75.0f, 0.175f), AB::FlickDelay, FP::ReleaseAfterDelay),
    W(eHero::HERO_BAPTISTE, "Baptiste", "baptiste_biotic_launcher", "Biotic Launcher", 0, 1, AC::HitscanBurst, Hitscan(0.07f), AB::FlickClamp, FP::TapOnHitWindow),
    W(eHero::HERO_BAPTISTE, "Baptiste", "baptiste_biotic_launcher_alt", "Biotic Launcher Alt Fire", 1, 2, AC::ProjectileExplosive, Projectile(60.0f, 0.20f, true), AB::FlickDelay, FP::ReleaseAfterDelay, 0.60f, kTemporaryProjectileFallbackNote),
    W(eHero::HERO_KIRIKO, "Kiriko", "kiriko_healing_ofuda", "Healing Ofuda", 0, 1, AC::Targeted, Projectile(30.0f, 0.0f), AB::Tracking, FP::ManualOnly),
    W(eHero::HERO_KIRIKO, "Kiriko", "kiriko_kunai", "Kunai", 1, 2, AC::ProjectileSingle, Projectile(90.0f, 0.195f), AB::FlickDelay, FP::ReleaseAfterDelay),
    W(eHero::HERO_JUNKERQUEEN, "Junker Queen", "junkerqueen_scattergun", "Scattergun", 0, 1, AC::Shotgun, Hitscan(0.04f), AB::FlickClamp, FP::TapOnHitWindow),
    W(eHero::HERO_SIGMA, "Sigma", "sigma_hyperspheres", "Hyperspheres", 0, 1, AC::ProjectileExplosive, Projectile(48.0f, 0.32f, true), AB::FlickDelay, FP::ReleaseAfterDelay),
    W(eHero::HERO_RAMATTRA, "Ramattra", "ramattra_void_accelerator", "Void Accelerator", 0, 1, AC::ProjectileAuto, Projectile(80.0f, 0.15f), AB::Tracking, FP::HoldWhileTracking),
    W(eHero::HERO_RAMATTRA, "Ramattra", "ramattra_pummel", "Pummel", 0, 2, AC::Melee, Projectile(105.0f, 0.575f, true), AB::FlickClamp, FP::TapOnHitWindow),
    W(eHero::HERO_LIFEWEAVER, "Lifeweaver", "lifeweaver_healing_blossom", "Healing Blossom", 0, 1, AC::Targeted, Projectile(60.0f, 0.25f, true), AB::Tracking, FP::ManualOnly),
    W(eHero::HERO_LIFEWEAVER, "Lifeweaver", "lifeweaver_thorn_volley", "Thorn Volley", 1, 2, AC::ProjectileAuto, Projectile(100.0f, 0.2f), AB::Tracking, FP::HoldWhileTracking),
    W(eHero::HERO_MAUGA, "Mauga", "mauga_incendiary_chaingun", "Incendiary Chaingun", 0, 1, AC::HitscanAuto, Hitscan(0.04f), AB::Tracking, FP::HoldWhileTracking),
    W(eHero::HERO_MAUGA, "Mauga", "mauga_volatile_chaingun", "Volatile Chaingun", 1, 2, AC::HitscanAuto, Hitscan(0.04f), AB::Tracking, FP::HoldWhileTracking),
    W(eHero::HERO_ILLARI, "Illari", "illari_solar_rifle", "Solar Rifle", 0, 1, AC::HitscanSingle, Hitscan(0.07f), AB::Flick, FP::TapOnHitWindow),
    W(eHero::HERO_ILLARI, "Illari", "illari_solar_rifle_alt", "Solar Rifle Alt Fire", 1, 2, AC::Beam, Hitscan(0.25f), AB::Tracking, FP::HoldWhileTracking),
    W(eHero::HERO_EMRE, "Emre", "emre_synthetic_burst_rifle", "Synthetic Burst Rifle", 0, 1, AC::HitscanBurst, Hitscan(0.07f), AB::FlickClamp, FP::TapOnHitWindow),
    W(eHero::HERO_EMRE, "Emre", "emre_synthetic_burst_rifle_ads", "Synthetic Burst Rifle ADS", 2, 2, AC::HitscanBurst, Hitscan(0.07f), AB::FlickClamp, FP::TapOnHitWindow),
    W(eHero::HERO_FREJA, "Freja", "freja_revdraw_crossbow", "Revdraw Crossbow", 0, 1, AC::ProjectileAuto, Projectile(125.0f, 0.175f), AB::Tracking, FP::HoldWhileTracking),
    W(eHero::HERO_FREJA, "Freja", "freja_take_aim", "Take Aim", 2, 2, AC::ProjectileExplosive, Projectile(125.0f, 0.175f, true), AB::FlickDelay, FP::ChargeRelease),
    W(eHero::HERO_VENTURE, "Venture", "venture_smart_excavator", "Smart Excavator", 0, 1, AC::ProjectileExplosive, Projectile(50.0f, 0.32f, true), AB::FlickDelay, FP::ReleaseAfterDelay),
    W(eHero::HERO_HAZARD, "Hazard", "hazard_bonespur", "Bonespur", 0, 1, AC::Shotgun, Projectile(140.0f, 0.05f), AB::FlickClamp, FP::TapOnHitWindow),
    W(eHero::HERO_JUNO, "Juno", "juno_mediblaster", "Mediblaster", 0, 1, AC::HitscanBurst, Hitscan(0.04f), AB::FlickClamp, FP::TapOnHitWindow),
    W(eHero::HERO_SIERRA, "Sierra", "sierra_helix_rifle", "Helix Rifle", 0, 1, AC::ProjectileAuto, Projectile(85.0f, 0.26f), AB::Tracking, FP::HoldWhileTracking),
    W(eHero::HERO_WUYANG, "Wuyang", "wuyang_xuanwu_staff", "Xuanwu Staff", 0, 1, AC::ProjectileExplosive, Projectile(25.0f, 0.42f, true), AB::FlickDelay, FP::ReleaseAfterDelay),
    W(eHero::HERO_JETPACKCAT, "Jetpack Cat", "jetpackcat_biotic_pawjectiles", "Biotic Pawjectiles", 0, 1, AC::Shotgun, Projectile(60.0f, 0.37f, true), AB::FlickClamp, FP::TapOnHitWindow),
    W(eHero::HERO_VENDETTA, "Vendetta", "vendetta_palatine_fang", "Palatine Fang", 0, 1, AC::Melee, Hitscan(0.0f), AB::FlickClamp, FP::TapOnHitWindow, 0.80f, "CASC 2.26.0 STULoadout + OW2 hero spec."),
    W(eHero::HERO_VENDETTA, "Vendetta", "vendetta_projected_edge", "Projected Edge", 1, 2, AC::ProjectileSingle, Projectile(37.0f, 0.35f), AB::FlickDelay, FP::ReleaseAfterDelay, 0.80f, "CASC 2.26.0 STULoadout + OW2 37 m/s wave projectile."),
    W(eHero::HERO_DOMINA, "Domina", "domina_photon_magnum", "Photon Magnum", 0, 1, AC::Beam, Hitscan(0.20f), AB::Tracking, FP::HoldWhileTracking, 0.80f, "CASC 2.26.0 STULoadout: 25m beam culminating in high-impact shot."),
    W(eHero::HERO_ANRAN, "Anran", "anran_zhuque_fans", "Zhuque Fans", 0, 1, AC::ProjectileSingle, Projectile(90.0f, 0.225f), AB::FlickDelay, FP::ReleaseAfterDelay, 0.85f, "CASC 2.26.0 STULoadout + OW2 wiki: 90 m/s, 0.225m radius."),
    W(eHero::HERO_ANRAN, "Anran", "anran_fan_the_flames", "Fan the Flames", 1, 2, AC::Shotgun, Hitscan(0.25f), AB::FlickClamp, FP::TapOnHitWindow, 0.75f, "CASC 2.26.0 STULoadout: short-range hot wind cone."),
    W(eHero::HERO_MIZUKI, "Mizuki", "mizuki_spirit_glaive", "Spirit Glaive", 0, 1, AC::ProjectileSingle, Projectile(60.0f, 0.20f), AB::FlickDelay, FP::ReleaseAfterDelay, 0.85f, "CASC 2.26.0 STULoadout + OW2 wiki: 60 m/s ricocheting projectile."),
    W(eHero::HERO_SHION, "Shion", "shion_kira_pistols", "Kira Pistols", 0, 1, AC::HitscanAuto, Hitscan(0.04f), AB::Tracking, FP::HoldWhileTracking, 0.85f, "un-dma-research/weapon_classification_update_20260724_zh.md: rapid-fire hitscan."),
    W(eHero::HERO_SHION, "Shion", "shion_execution", "Execution", 1, 2, AC::Shotgun, Hitscan(0.05f), AB::FlickClamp, FP::ChargeRelease, 0.80f, "un-dma-research/weapon_classification_update_20260724_zh.md: X-shaped hitscan volley."),
    W(eHero::HERO_DMON, "D.Mon", "dmon_plasma_saber", "Plasma Saber", 0, 1, AC::Melee, Hitscan(0.0f), AB::FlickClamp, FP::TapOnHitWindow, 0.80f, "CASC 2.26.0 STULoadout: mech primary melee saber."),
    W(eHero::HERO_DMON, "D.Mon", "dmon_fusion_repeater", "Fusion Repeater", 0, 2, AC::HitscanAuto, Hitscan(0.05f), AB::Tracking, FP::HoldWhileTracking, 0.80f, "CASC 2.26.0 STULoadout: rapid-fire hitscan repeater / pilot form."),
    W(eHero::HERO_DOCTRINE, "Doctrine", "doctrine_eternal_scepter", "Eternal Scepter", 0, 1, AC::HitscanSingle, Hitscan(0.07f), AB::Flick, FP::TapOnHitWindow, 0.80f, "CASC 2.26.0 STULoadout: mid-range hitscan scepter."),
    W(eHero::HERO_HUDSON, "Hudson", "hudson_interrogator", "Interrogator", 0, 1, AC::Shotgun, Hitscan(0.05f), AB::FlickClamp, FP::TapOnHitWindow, 0.85f, "CASC 2.26.0 STULoadout: 4-shot hitscan triangular volley handgun."),
};

} // namespace

const WeaponSpec* ResolveWeaponSpec(uint64_t heroId, int action)
{
    const WeaponSpec* firstForHero = nullptr;
    const WeaponSpec* firstBaseForHero = nullptr;
    const WeaponSpec* baseForAction = nullptr;
    const WeaponSpec* variantForAction = nullptr;
    const bool perkOn = HeroPerkRuntime::IsEffectivePerkOn(heroId);

    for (const WeaponSpec& spec : kWeaponSpecs) {
        if (spec.heroId != heroId)
            continue;

        if (!firstForHero)
            firstForHero = &spec;

        const bool isVariant = spec.variantRequirement != RuntimeVariantRequirement::None;
        if (!isVariant && !firstBaseForHero)
            firstBaseForHero = &spec;

        if (spec.action != action)
            continue;

        if (isVariant) {
            if (spec.variantRequirement == RuntimeVariantRequirement::PerkOn && perkOn)
                variantForAction = &spec;
            continue;
        }

        if (!baseForAction)
            baseForAction = &spec;
    }

    if (variantForAction)
        return variantForAction;
    if (baseForAction)
        return baseForAction;
    return firstBaseForHero ? firstBaseForHero : firstForHero;
}

const WeaponSpec* ResolveDefaultWeaponSpec(uint64_t heroId)
{
    return ResolveWeaponSpec(heroId, 0);
}

bool UsesInstantHitRadiusDefault(AimClass aimClass)
{
    return aimClass == AimClass::HitscanSingle || aimClass == AimClass::HitscanAuto ||
        aimClass == AimClass::HitscanBurst;
}

bool SetInstantHitDefaultRadius(float radius)
{
    if (!std::isfinite(radius) || radius < 0.0f || radius > kMaxPredictionProjectileRadius)
        return false;
    std::lock_guard lock(Config::predictionProfilesMutex);
    if (radius != Config::instantHitDefaultRadius) {
        Config::instantHitDefaultRadius = radius;
        Config::predictionProfilesVersion.fetch_add(1, std::memory_order_release);
    }
    return true;
}

PredictionProfile ResolvePredictionProfile(const WeaponSpec* weapon)
{
    PredictionProfile profile{};
    if (weapon) {
        profile.profileId = weapon->weaponId.data();
        profile.heroId = weapon->heroId;
        profile.actionId = weapon->action;
        profile.projectile = weapon->projectile;
    }
    std::lock_guard<std::mutex> lock(Config::predictionProfilesMutex);
    const auto it = Config::predictionProfiles.find(profile.profileId);
    if (it != Config::predictionProfiles.end()) {
        profile = it->second;
    } else if (!profile.profileId.empty()) {
        // Resolve is the runtime initialization path. Aim and Trigger then
        // consume the same profile even before the editor page is opened.
        Config::predictionProfiles.emplace(profile.profileId, profile);
        Config::predictionProfilesVersion.fetch_add(1, std::memory_order_release);
    }
    if (profile.profileId.empty())
        profile.profileId = weapon ? std::string(weapon->weaponId) : "default";
    return weapon ? EffectivePredictionProfile(std::move(profile), *weapon) : profile;
}

PredictionProfile ResolvePredictionProfile(std::string_view profileId,
                                           uint64_t heroId,
                                           int actionId,
                                           const ProjectileSpec& fallback)
{
    PredictionProfile profile{};
    profile.profileId = std::string(profileId);
    profile.heroId = heroId;
    profile.actionId = actionId;
    profile.projectile = fallback;
    std::lock_guard<std::mutex> lock(Config::predictionProfilesMutex);
    const auto it = Config::predictionProfiles.find(profile.profileId);
    if (it != Config::predictionProfiles.end())
        return it->second;
    Config::predictionProfiles.emplace(profile.profileId, profile);
    Config::predictionProfilesVersion.fetch_add(1, std::memory_order_release);
    return profile;
}

std::vector<PredictionProfile> SnapshotPredictionProfiles(float* instantHitRadius)
{
    std::lock_guard<std::mutex> lock(Config::predictionProfilesMutex);
    if (instantHitRadius) *instantHitRadius = Config::instantHitDefaultRadius;
    bool changed = false;
    for (const WeaponSpec& weapon : kWeaponSpecs) {
        if (weapon.weaponId.empty()) continue;
        const std::string profileId(weapon.weaponId);
        if (Config::predictionProfiles.find(profileId) != Config::predictionProfiles.end())
            continue;
        PredictionProfile profile{};
        profile.profileId = profileId;
        profile.heroId = weapon.heroId;
        profile.actionId = weapon.action;
        profile.projectile = weapon.projectile;
        Config::predictionProfiles.emplace(profileId, std::move(profile));
        changed = true;
    }
    for (const HeroSkillDefinition& definition : AllHeroSkillDefinitions()) {
        if (!definition.skillId || !*definition.skillId)
            continue;
        const std::string profileId = std::string("skill:") + definition.skillId;
        if (Config::predictionProfiles.find(profileId) != Config::predictionProfiles.end())
            continue;

        PredictionProfile profile{};
        profile.profileId = profileId;
        profile.heroId = definition.heroId;
        profile.actionId = static_cast<int>(definition.inputAction);
        profile.projectile.enabledByDefault = definition.defaultSettings.projectileSpeed > 0.0f;
        profile.projectile.projectileSpeed = definition.defaultSettings.projectileSpeed;
        profile.projectile.gravity = definition.defaultSettings.projectileGravity;
        profile.projectile.projectileRadius = definition.defaultSettings.projectileRadius;
        profile.projectile.castDelayMs = definition.defaultSettings.preFireDelayMs;
        const std::string physicsId = definition.castGroup && *definition.castGroup
            ? definition.castGroup : definition.skillId;
        if (const auto* physics = FindProjectilePhysicsProfile(
                physicsId == "energy-javelin" ? "orisa_energy_javelin" :
                physicsId == "particle-bomb" ? "zarya_particle_cannon_alt" : physicsId)) {
            if (profile.projectile.projectileSpeed <= 0.0f)
                profile.projectile.projectileSpeed = physics->referenceSpeed;
            profile.projectile.gravity = profile.projectile.gravity || physics->gravityAcceleration > 0.0f;
            profile.projectile.gravityAcceleration = physics->gravityAcceleration;
            profile.projectile.launchDirectionUpBias = physics->launchDirectionUpBias;
            profile.projectile.castDelayMs = (std::max)(profile.projectile.castDelayMs,
                                                         physics->castDelayMs);
        }
        Config::predictionProfiles.emplace(profileId, std::move(profile));
        changed = true;
    }
    if (changed)
        Config::predictionProfilesVersion.fetch_add(1, std::memory_order_release);
    std::vector<PredictionProfile> profiles;
    profiles.reserve(Config::predictionProfiles.size());
    for (const auto& item : Config::predictionProfiles) {
        const auto weapon = std::find_if(kWeaponSpecs.begin(), kWeaponSpecs.end(), [&](const WeaponSpec& spec) {
            return spec.weaponId == item.first;
        });
        profiles.push_back(weapon == kWeaponSpecs.end() || weapon->weaponId.empty()
            ? item.second : EffectivePredictionProfile(item.second, *weapon));
    }
    std::sort(profiles.begin(), profiles.end(), [](const auto& lhs, const auto& rhs) {
        return lhs.profileId < rhs.profileId;
    });
    return profiles;
}

bool UpdatePredictionProfile(const PredictionProfile& profile)
{
    if (profile.profileId.empty() || !std::isfinite(profile.projectile.projectileSpeed) ||
        !std::isfinite(profile.projectile.projectileRadius) ||
        !std::isfinite(profile.projectile.gravityAcceleration) ||
        !std::isfinite(profile.projectile.castDelayMs))
        return false;
    PredictionProfile normalized = profile;
    normalized.configVersion = (std::max)(1, normalized.configVersion);
    normalized.projectile.projectileSpeed = (std::max)(0.0f, normalized.projectile.projectileSpeed);
    normalized.projectile.projectileRadius = (std::max)(0.0f, normalized.projectile.projectileRadius);
    normalized.projectile.chargeMinSpeed = (std::max)(0.0f, normalized.projectile.chargeMinSpeed);
    normalized.projectile.chargeMaxSpeed = (std::max)(normalized.projectile.chargeMinSpeed,
                                                       normalized.projectile.chargeMaxSpeed);
    normalized.projectile.gravityAcceleration = (std::max)(0.0f, normalized.projectile.gravityAcceleration);
    normalized.projectile.castDelayMs = (std::max)(0.0f, normalized.projectile.castDelayMs);
    normalized.algorithm = ClampPredictionAlgorithm(normalized.algorithm);
    normalized.algorithmProfileId = PredictionAlgorithmId(normalized.algorithm);
    std::lock_guard<std::mutex> lock(Config::predictionProfilesMutex);
    const auto existing = Config::predictionProfiles.find(normalized.profileId);
    if (existing != Config::predictionProfiles.end() &&
        normalized.configVersion <= existing->second.configVersion)
        normalized.configVersion = existing->second.configVersion + 1;
    Config::predictionProfiles[normalized.profileId] = std::move(normalized);
    Config::predictionProfilesVersion.fetch_add(1, std::memory_order_release);
    return true;
}

bool ResetPredictionProfile(std::string_view profileId)
{
    if (profileId.empty())
        return false;
    std::lock_guard<std::mutex> lock(Config::predictionProfilesMutex);
    const auto erased = Config::predictionProfiles.erase(std::string(profileId));
    if (erased > 0)
        Config::predictionProfilesVersion.fetch_add(1, std::memory_order_release);
    return erased > 0;
}

bool ActionUsesBallisticPrediction(uint64_t heroId, int action)
{
    if (heroId == 0)
        return true;
    const WeaponSpec* weapon = ResolveWeaponSpec(heroId, action);
    if (!weapon)
        return false;
    const PredictionProfile profile = ResolvePredictionProfile(weapon);
    return profile.projectile.enabledByDefault &&
        (profile.projectile.projectileSpeed > 0.0f || profile.projectile.chargeMaxSpeed > 0.0f);
}

const WeaponSpec* WeaponSpecsBegin()
{
    return kWeaponSpecs.data();
}

const WeaponSpec* WeaponSpecsEnd()
{
    return kWeaponSpecs.data() + kWeaponSpecs.size();
}

std::size_t WeaponSpecCount()
{
    return kWeaponSpecs.size();
}

bool HeroHasAttackAction(uint64_t heroId, int action)
{
    for (const WeaponSpec& spec : kWeaponSpecs) {
        if (spec.heroId == heroId &&
            spec.action == action &&
            spec.variantRequirement == RuntimeVariantRequirement::None) {
            return true;
        }
    }
    return false;
}

bool HeroUsesScopedStanceActions(uint64_t heroId)
{
    return HeroHasAttackAction(heroId, 0) && HeroHasAttackAction(heroId, 2);
}

const char* AttackActionNameForHero(uint64_t heroId, int action)
{
    if (HeroUsesScopedStanceActions(heroId) && action == 0)
        return "Unscoped";
    return Labels::AttackActionName(action);
}

const char* AttackActionCompactNameForHero(uint64_t heroId, int action)
{
    if (HeroUsesScopedStanceActions(heroId) && action == 0)
        return "Unscoped";
    return Labels::AttackActionCompactName(action);
}

const char* AimClassName(AimClass value)
{
    switch (value) {
    case AimClass::HitscanSingle: return "HitscanSingle";
    case AimClass::HitscanAuto: return "HitscanAuto";
    case AimClass::HitscanBurst: return "HitscanBurst";
    case AimClass::ProjectileSingle: return "ProjectileSingle";
    case AimClass::ProjectileAuto: return "ProjectileAuto";
    case AimClass::ProjectileExplosive: return "ProjectileExplosive";
    case AimClass::Shotgun: return "Shotgun";
    case AimClass::Beam: return "Beam";
    case AimClass::Targeted: return "Targeted";
    case AimClass::Melee: return "Melee";
    case AimClass::Movement: return "Movement";
    default: return "Unknown";
    }
}

const char* RuntimeVariantRequirementName(RuntimeVariantRequirement value)
{
    switch (value) {
    case RuntimeVariantRequirement::PerkOn: return "PerkOn";
    case RuntimeVariantRequirement::None:
    default: return "None";
    }
}

int MouseButtonForAttackAction(int action)
{
    switch (action) {
    case 1: // Secondary Fire
    case 2: // Scoped
        return 1;
    case 0: // Primary Fire
    case 3: // Unscoped
        return 0;
    default:
        return -1;
    }
}

uint32_t FireKeyMaskForMouseButton(int button)
{
    switch (button) {
    case 0: return 0x1u;
    case 1: return 0x2u;
    case 2: return 0x4u;
    default: return 0u;
    }
}

namespace {

int GeneratedFireMouseButtonForAttackAction(int action)
{
    switch (action) {
    case 1: // Secondary Fire
        return 1;
    case 0: // Primary Fire
    case 2: // Scoped shots still fire with left while right holds stance.
    case 3: // Unscoped
        return 0;
    default:
        return -1;
    }
}

} // namespace

uint32_t FireKeyMaskForAttackAction(int action)
{
    return FireKeyMaskForMouseButton(GeneratedFireMouseButtonForAttackAction(action));
}

int ResolveGeneratedFireMouseButton(const WeaponSpec* weapon, int fallbackAction)
{
    if (weapon && weapon->control.generatedFireButton != kWeaponControlUseActionButton)
        return weapon->control.generatedFireButton;
    return GeneratedFireMouseButtonForAttackAction(fallbackAction);
}

int ResolveTrackingHoldMouseButton(const WeaponSpec* weapon, int fallbackAction)
{
    if (weapon && weapon->control.trackingHoldButton != kWeaponControlUseActionButton)
        return weapon->control.trackingHoldButton;
    return ResolveGeneratedFireMouseButton(weapon, fallbackAction);
}

uint32_t ResolveGeneratedFireKeyMask(const WeaponSpec* weapon, int fallbackAction)
{
    return FireKeyMaskForMouseButton(ResolveGeneratedFireMouseButton(weapon, fallbackAction));
}

const char* AimBehaviorName(AimBehaviorType value)
{
    switch (value) {
    case AimBehaviorType::Tracking: return "Tracking";
    case AimBehaviorType::Flick: return "Flick";
    case AimBehaviorType::Flick2nd: return "Flick2nd";
    case AimBehaviorType::Reacquire: return "Reacquire";
    case AimBehaviorType::MagneticTrigger: return "MagneticTrigger";
    default: return "Tracking";
    }
}

const char* FirePolicyName(FirePolicyType value)
{
    switch (value) {
    case FirePolicyType::ManualOnly: return "Manual Only";
    case FirePolicyType::TrackingWithHold: return "Tracking With Hold";
    case FirePolicyType::SingleShot: return "Single Shot";
    case FirePolicyType::ReleaseAfterDelay: return "Release After Delay";
    case FirePolicyType::TimedBurst: return "Timed Burst";
    case FirePolicyType::ChargeRelease: return "Charge and Release";
    case FirePolicyType::KeepFiring: return "Keep Firing";
    default: return "Manual Only";
    }
}

const char* PredictionOverrideName(PredictionOverrideMode value)
{
    switch (value) {
    case PredictionOverrideMode::Auto: return "Auto";
    case PredictionOverrideMode::ForceOn: return "Force On";
    case PredictionOverrideMode::ForceOff: return "Force Off";
    default: return "Auto";
    }
}

} // namespace OW
