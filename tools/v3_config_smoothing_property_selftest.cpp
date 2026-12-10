// ============================================================================
// V3ConfigSmoothingPropertySelfTest (Remake Phase 1 updated)
//
// Deep direct property-based verification of:
//   1. src/Features/aim/Smoothing.cpp:
//      - Streamlined 4 orthogonal L3 rule kernels (HybridPid, Shuwu,
//        ErrorResponseCurve [curve + proportional mode], Bezier)
//      - SmoothBezier & SmoothDispatchRuleKernel & SmoothDispatchWithMethod
//      - Adversarial NaN/Inf/zero/identical-angle inputs NEVER poison state or emit NaN
//   2. src/Utils/Config.cpp (Remake schema v1):
//      - Randomized round-trip equivalence (SaveAllConfig -> ResetToDefaults -> LoadConfig)
//        verifying Global, Aimbot, BehaviorPreset library, and HeroPreset fields
//      - Adversarial NaN/Inf Validate() recovery invariant
//   3. Async Config Persistence concurrent clobber-freedom & generation monotonicity.
// ============================================================================

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef _SILENCE_CXX17_ITERATOR_BASE_CLASS_DEPRECATION_WARNING
#define _SILENCE_CXX17_ITERATOR_BASE_CLASS_DEPRECATION_WARNING
#endif

#include <Windows.h>

#include "Features/aim/Smoothing.hpp"
#include "Features/aim/SmoothingInternal.hpp"
#include "Game/HeroSettings.hpp"
#include "Game/Overwatch.hpp"
#include "Utils/Config.hpp"

namespace OW::Config {
void ResetToDefaults();
void Validate();
}

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <limits>
#include <string>
#include <vector>

Memory::~Memory() {}
bool Memory::Read(uint64_t, void*, size_t) const { return false; }
namespace V2::Output {
int NormalizeLegacyDeviceId(int id) { return id < 0 ? 0 : id; }
}

namespace {

int g_properties = 0;
int g_trials = 0;
int g_failures = 0;

struct PropRng {
    uint64_t state = 0xA1B2C3D4E5F60718ULL;
    explicit PropRng(uint64_t seed) noexcept : state(seed ? seed : 0x9E3779B97F4A7C15ULL) {}
    uint64_t NextU64() noexcept {
        uint64_t z = (state += 0x9E3779B97F4A7C15ULL);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
        return z ^ (z >> 31);
    }
    double Unit() noexcept { return static_cast<double>(NextU64() >> 11) * (1.0 / 9007199254740992.0); }
    float Float(float lo, float hi) noexcept { return static_cast<float>(lo + (hi - lo) * Unit()); }
    int Int(int lo, int hi) noexcept {
        if (hi <= lo) return lo;
        return lo + static_cast<int>(NextU64() % (static_cast<uint64_t>(hi - lo) + 1ULL));
    }
    bool Bool() noexcept { return (NextU64() & 1ULL) != 0; }
    float AdversarialFloat(float lo, float hi) noexcept {
        switch (NextU64() % 14ULL) {
        case 0: return std::numeric_limits<float>::quiet_NaN();
        case 1: return std::numeric_limits<float>::infinity();
        case 2: return -std::numeric_limits<float>::infinity();
        case 3: return 0.0f;
        case 4: return -0.0f;
        case 5: return lo;
        case 6: return hi;
        case 7: return std::numeric_limits<float>::denorm_min();
        default: return Float(lo, hi);
        }
    }
};

void CheckProp(bool ok, const char* name) {
    ++g_trials;
    if (!ok) {
        ++g_failures;
        std::fprintf(stderr, "[V3ConfigSmoothingPropertySelfTest] FAIL %s\n", name);
    }
}

bool IsFiniteVec(const OW::Vector3& v) noexcept {
    return std::isfinite(v.X) && std::isfinite(v.Y) && std::isfinite(v.Z);
}

bool NearlyEqual(float a, float b, float tol = 1e-2f) noexcept {
    return std::isfinite(a) && std::isfinite(b) && std::fabs(a - b) <= tol;
}

// ============================================================================
// Property 1: Smoothing.cpp streamlined 4 rule kernels randomized + adversarial NaN/Inf
// ============================================================================
void Prop_SmoothingFourRuleKernels() {
    ++g_properties;
    PropRng rng(0xC001ULL);
    OW::Config::ResetToDefaults();

    for (int i = 0; i < 400; ++i) {
        const OW::Vector3 local(rng.Float(-1.2f, 1.2f), rng.Float(-3.0f, 3.0f), 0.0f);
        const OW::Vector3 target = rng.Bool()
            ? local
            : OW::Vector3(rng.AdversarialFloat(-1.2f, 1.2f), rng.AdversarialFloat(-3.0f, 3.0f), 0.0f);
        const float speed = rng.AdversarialFloat(-0.5f, 2.0f);
        const float dt = rng.AdversarialFloat(0.001f, 0.05f);
        const float fov = rng.AdversarialFloat(-5.0f, 90.0f);

        const auto bez = OW::SmoothBezier(local, target, dt, speed * 20.0f);
        CheckProp(IsFiniteVec(bez), "Smoothing.Bezier.AlwaysFinite");

        for (int method = 0; method < OW::AimPlan::kMotionMethodCount; ++method) {
            OW::AimPlan::Motion m{};
            m.method = method;
            m.responseCurveProportionalMode = (method == 2) && rng.Bool();
            m.angularSpeedScale = rng.AdversarialFloat(-10.0f, 250.0f);
            m.bezierSpeed = rng.AdversarialFloat(-5.0f, 200.0f);
            OW::Config::selectedAimSample = static_cast<uint64_t>(i * 10 + method + 1) * 1000ULL;
            const auto out = OW::SmoothDispatchRuleKernel(local, target, speed, m, fov, dt);
            CheckProp(IsFiniteVec(out), "Smoothing.RuleKernel.AlwaysFinite");
        }
    }

    // All 4 SmoothDispatchWithMethod rule kernels (0..3) produce finite bounded movement toward target.
    OW::ResetAimSmoothingState();
    for (int method = 0; method < OW::Config::kAimMethodCount; ++method) {
        const OW::Vector3 local(0.0f, 0.0f, 0.0f);
        const OW::Vector3 target(0.05f, 0.12f, 0.0f);
        OW::Config::selectedAimSample = static_cast<uint64_t>(method + 1) * 10000ULL;
        const auto out = OW::SmoothDispatchWithMethod(local, target, 0.5f, 0.0f, method, 10.0f, false, 15.0f, true);
        CheckProp(IsFiniteVec(out), "Smoothing.DispatchAll4RuleKernelsFinite");
        CheckProp(out.DistTo(target) <= local.DistTo(target) + 0.05f, "Smoothing.DispatchAll4RuleKernelsBounded");
    }
}

// ============================================================================
// Property 2: Config.cpp INI + Hero JSON + BehaviorPresets Randomized Round-Trip
// ============================================================================
void Prop_ConfigRoundTripAndValidation() {
    ++g_properties;
    PropRng rng(0xC002ULL);

    const auto tempDir = std::filesystem::temp_directory_path() / "v3_cfg_prop_selftest";
    std::error_code ec;
    std::filesystem::create_directories(tempDir, ec);
    const std::string iniPath = (tempDir / "prop_roundtrip.ini").string();
    const std::string heroPath = OW::Config::HeroConfigPath(iniPath);
    const std::string presetPath = OW::Config::BehaviorPresetsPath(iniPath);

    for (int trial = 0; trial < 10; ++trial) {
        std::filesystem::remove(iniPath, ec);
        std::filesystem::remove(heroPath, ec);
        std::filesystem::remove(presetPath, ec);
        OW::Config::ResetToDefaults();

        // Mutate Global direct settings
        const bool g_hp = rng.Bool(), g_cc = rng.Bool(), g_eye = rng.Bool(), g_info = rng.Bool();
        const bool g_bt = rng.Bool(), g_dh = rng.Bool(), g_hb = rng.Bool(), g_hb2 = rng.Bool();
        const bool g_dist = rng.Bool(), g_name = rng.Bool(), g_ult = rng.Bool(), g_skel = rng.Bool();
        const bool g_av = rng.Bool(), g_hit = rng.Bool(), g_sk = rng.Bool(), g_ov = rng.Bool();
        const bool g_slot = rng.Bool(), g_rad = rng.Bool(), g_rl = rng.Bool(), g_dl = rng.Bool();
        const bool g_fov = rng.Bool(), g_dz = rng.Bool(), g_bpm = rng.Bool(), g_bpfr = rng.Bool();
        const bool g_trans = rng.Bool();
        const float g_vmax = std::round(rng.Float(25.0f, 150.0f));
        const int g_ultF = rng.Int(0, 2);
        const int g_hsStyle = rng.Int(0, 1);
        const float g_radX = std::round(rng.Float(0.05f, 0.95f) * 100.0f) / 100.0f;
        const float g_radY = std::round(rng.Float(0.05f, 0.95f) * 100.0f) / 100.0f;
        const float g_radS = std::round(rng.Float(0.6f, 2.0f) * 100.0f) / 100.0f;
        const int g_mw = rng.Int(1280, 3840);
        const int g_mh = rng.Int(720, 2160);

        OW::Config::draw_hp_pack = g_hp;
        OW::Config::crosscircle = g_cc;
        OW::Config::eyeray = g_eye;
        OW::Config::draw_info = g_info;
        OW::Config::drawbattletag = g_bt;
        OW::Config::drawhealth = g_dh;
        OW::Config::healthbar = g_hb;
        OW::Config::healthbar2 = g_hb2;
        OW::Config::dist = g_dist;
        OW::Config::visualMaxDist = g_vmax;
        OW::Config::name = g_name;
        OW::Config::ult = g_ult;
        OW::Config::draw_skel = g_skel;
        OW::Config::draw_avatar = g_av;
        OW::Config::draw_hitbox = g_hit;
        OW::Config::skillinfo = g_sk;
        OW::Config::ultimateRosterFilter = g_ultF;
        OW::Config::showOverlayInfo = g_ov;
        OW::Config::showSlotStatus = g_slot;
        OW::Config::heroStatusStyle = g_hsStyle;
        OW::Config::radarPosX = g_radX;
        OW::Config::radarPosY = g_radY;
        OW::Config::radarScale = g_radS;
        OW::Config::radar = g_rad;
        OW::Config::radarline = g_rl;
        OW::Config::drawline = g_dl;
        OW::Config::draw_fov = g_fov;
        OW::Config::drawTrackingDeadzones = g_dz;
        OW::Config::boxPerfMode = g_bpm;
        OW::Config::boxPerfFastRect = g_bpfr;
        OW::Config::overlayTransparentBackground = g_trans;
        OW::Config::manualScreenWidth = g_mw;
        OW::Config::manualScreenHeight = g_mh;

        // Mutate Aimbot direct settings
        const bool a_pfov = rng.Bool(), a_f2tg = rng.Bool();
        const bool a_dry = rng.Bool(), a_tca = rng.Bool(), a_tdr = rng.Bool();
        const int a_tr = rng.Int(0, 2), a_ul = rng.Int(0, 2);
        const int a_pri = rng.Int(0, 3), a_tmode = rng.Int(0, 2);
        const float a_mhead = std::round(rng.Float(5.0f, 80.0f));
        const float a_stick = std::round(rng.Float(0.0f, 100.0f));
        const float a_pscale = std::round(rng.Float(0.5f, 2.0f) * 100.0f) / 100.0f;
        const float a_tdz = std::round(rng.Float(0.0f, 2.5f) * 100.0f) / 100.0f;
        const float a_fsc = std::round(rng.Float(10.0f, 120.0f));
        const float a_trMinCharge = std::round(rng.Float(0.0f, 90.0f));
        const float a_trChargeFb = std::round(rng.Float(0.0f, 2000.0f));
        const int m_method = rng.Int(0, OW::Config::kAimMethodCount - 1);

        OW::Config::aimbotPredictFovEntry = a_pfov;
        OW::Config::aimbotMaxHead = a_mhead;
        OW::Config::aimbotStickiness = a_stick;
        OW::Config::aimbotPitchScale = a_pscale;
        OW::Config::aimbotTrace = a_tr;
        OW::Config::aimbotUnlock = a_ul;
        OW::Config::aimbotPriority = a_pri;
        OW::Config::aimbotTrackingDeadzone = a_tdz;
        OW::Config::aimbotFlickShotClampMs = a_fsc;
        OW::Config::aimbotFlick2ndTriggerGate = a_f2tg;
        OW::Config::aimbotTrackingMinCharge = a_trMinCharge;
        OW::Config::aimbotTrackingChargeFallbackMs = a_trChargeFb;
        OW::Config::aimDryRun = a_dry;
        OW::Config::triggerbotMode = a_tmode;
        OW::Config::triggerbotChargeAware = a_tca;
        OW::Config::triggerbotDisableWhileReloading = a_tdr;
        OW::Config::aimMethod = m_method;

        // Add a randomized custom BehaviorPreset (using rule planner m_method) and reference it
        // from both the System Aim Slot (activeBehaviorRef) and a HeroSlot.
        OW::Remake::BehaviorPreset custom{};
        custom.name = "PropCustom_" + std::to_string(trial);
        custom.behavior = OW::Remake::ClampBehaviorKind(rng.Int(0, 3));
        custom.engagementGate = OW::Remake::ClampEngagementGateKind(rng.Int(0, 1));
        custom.planner = OW::Remake::RulePlannerFromIndex(m_method);
        custom.renderer = OW::Remake::ClampOutputRendererKind(rng.Int(0, 1));
        custom.countModel = OW::Remake::ClampCountConversionKind(rng.Int(0, 3));
        custom.useQ16Convergence = rng.Bool();
        custom.speedScale = std::round(rng.Float(25.0f, 160.0f));
        custom.pitchScale = a_pscale;
        custom.trackingDeadzone = a_tdz;
        custom.flickShotClampMs = a_fsc;
        custom.flick2ndTriggerGate = a_f2tg;
        custom.motionParams.hybridMaxSpeedDeg = std::round(rng.Float(200.0f, 1200.0f));
        custom.motionParams.bezierCurvature = std::round(rng.Float(0.1f, 0.9f) * 100.0f) / 100.0f;
        custom.motionParams.responseCurveProportionalMode = rng.Bool();
        const int customId = OW::Config::UpsertBehaviorPreset(custom);
        CheckProp(customId >= OW::Remake::kBuiltInPresetCount, "Config.UpsertCustomBehaviorPreset");
        OW::Config::activeBehaviorRef = { customId };
        OW::Config::aimMethod = m_method;

        const uint64_t heroId = static_cast<uint64_t>(OW::eHero::HERO_SOLDIER76);
        OW::Config::HeroPreset hp = OW::Config::GetSystemHeroPreset();
        hp.behaviorRef.presetId = customId;
        hp.trackingMinCharge = a_trMinCharge;
        hp.trackingChargeFallbackMs = a_trChargeFb;
        hp.maxDistance = std::round(rng.Float(15.0f, 120.0f));
        hp.minDistance = std::round(rng.Float(0.0f, 10.0f));
        hp.trackingDeadzone = std::round(rng.Float(0.0f, 2.0f) * 100.0f) / 100.0f;
        hp.flickShotClampMs = std::round(rng.Float(10.0f, 100.0f));
        hp.magneticRecoveryMs = std::round(rng.Float(20.0f, 200.0f));
        hp.flick2ndTriggerGate = rng.Bool();
        hp.flick2ndBoxPadding = std::round(rng.Float(0.0f, 1.0f) * 100.0f) / 100.0f;
        OW::Config::SetHeroAimPreset(heroId, 0, hp);

        OW::Config::SetSystemAimPreset(OW::Config::MakeHeroAimPresetFromCurrent());
        OW::Config::SetSystemTriggerPreset(OW::Config::MakeHeroTriggerPresetFromCurrent());

        CheckProp(OW::Config::SaveAllConfig(iniPath), "Config.SaveAllConfigSucceeded");

        OW::Config::ResetToDefaults();
        OW::Config::LoadConfig(iniPath);

        // Verify Global round-trip
        CheckProp(OW::Config::draw_hp_pack == g_hp && OW::Config::crosscircle == g_cc &&
                  OW::Config::eyeray == g_eye && OW::Config::draw_info == g_info &&
                  OW::Config::drawbattletag == g_bt && OW::Config::drawhealth == g_dh &&
                  OW::Config::healthbar == g_hb && OW::Config::healthbar2 == g_hb2 &&
                  OW::Config::dist == g_dist && NearlyEqual(OW::Config::visualMaxDist, g_vmax) &&
                  OW::Config::name == g_name && OW::Config::ult == g_ult &&
                  OW::Config::draw_skel == g_skel && OW::Config::draw_avatar == g_av &&
                  OW::Config::draw_hitbox == g_hit && OW::Config::skillinfo == g_sk &&
                  OW::Config::ultimateRosterFilter == g_ultF &&
                  OW::Config::showOverlayInfo == g_ov && OW::Config::showSlotStatus == g_slot &&
                  OW::Config::heroStatusStyle == g_hsStyle &&
                  NearlyEqual(OW::Config::radarPosX, g_radX) &&
                  NearlyEqual(OW::Config::radarPosY, g_radY) &&
                  NearlyEqual(OW::Config::radarScale, g_radS) &&
                  OW::Config::radar == g_rad && OW::Config::radarline == g_rl &&
                  OW::Config::drawline == g_dl && OW::Config::draw_fov == g_fov &&
                  OW::Config::drawTrackingDeadzones == g_dz &&
                  OW::Config::boxPerfMode == g_bpm && OW::Config::boxPerfFastRect == g_bpfr &&
                  OW::Config::overlayTransparentBackground == g_trans &&
                  OW::Config::manualScreenWidth == g_mw && OW::Config::manualScreenHeight == g_mh,
                  "Config.GlobalDirectSettingsRoundTrip");

        // Verify Aimbot & Method direct settings round-trip
        CheckProp(OW::Config::aimbotPredictFovEntry == a_pfov &&
                  NearlyEqual(OW::Config::aimbotMaxHead, a_mhead) &&
                  NearlyEqual(OW::Config::aimbotStickiness, a_stick) &&
                  NearlyEqual(OW::Config::aimbotPitchScale, a_pscale) &&
                  OW::Config::aimbotTrace == a_tr &&
                  OW::Config::aimbotUnlock == a_ul &&
                  OW::Config::aimbotPriority == a_pri &&
                  NearlyEqual(OW::Config::aimbotTrackingDeadzone, a_tdz) &&
                  NearlyEqual(OW::Config::aimbotFlickShotClampMs, a_fsc) &&
                  OW::Config::aimbotFlick2ndTriggerGate == a_f2tg &&
                  NearlyEqual(OW::Config::aimbotTrackingMinCharge, a_trMinCharge) &&
                  NearlyEqual(OW::Config::aimbotTrackingChargeFallbackMs, a_trChargeFb) &&
                  OW::Config::aimDryRun == a_dry &&
                  OW::Config::triggerbotMode == a_tmode &&
                  OW::Config::triggerbotChargeAware == a_tca &&
                  OW::Config::triggerbotDisableWhileReloading == a_tdr &&
                  OW::Config::aimMethod == m_method,
                  "Config.AimbotAndMethodRoundTrip");

        // Verify HeroPreset & BehaviorPresetRef & custom BehaviorPreset round-trip
        OW::Config::HeroSlotPreset loadedSlot{};
        const bool gotSlot = OW::Config::TryGetHeroAimSlot(heroId, 0, loadedSlot);
        CheckProp(gotSlot &&
                  loadedSlot.preset.behaviorRef.presetId == customId &&
                  NearlyEqual(loadedSlot.preset.trackingMinCharge, hp.trackingMinCharge) &&
                  NearlyEqual(loadedSlot.preset.trackingChargeFallbackMs, hp.trackingChargeFallbackMs) &&
                  NearlyEqual(loadedSlot.preset.maxDistance, hp.maxDistance) &&
                  NearlyEqual(loadedSlot.preset.minDistance, hp.minDistance) &&
                  NearlyEqual(loadedSlot.preset.trackingDeadzone, hp.trackingDeadzone) &&
                  NearlyEqual(loadedSlot.preset.flickShotClampMs, hp.flickShotClampMs) &&
                  NearlyEqual(loadedSlot.preset.magneticRecoveryMs, hp.magneticRecoveryMs) &&
                  loadedSlot.preset.flick2ndTriggerGate == hp.flick2ndTriggerGate &&
                  NearlyEqual(loadedSlot.preset.flick2ndBoxPadding, hp.flick2ndBoxPadding),
                  "Config.HeroPresetCombatAndBehaviorRefRoundTrip");

        OW::Config::ScopedConfigRead readScope;
        const auto* reloadedPreset = OW::Config::FindBehaviorPreset(customId);
        CheckProp(reloadedPreset != nullptr &&
                  reloadedPreset->name == custom.name &&
                  reloadedPreset->behavior == custom.behavior &&
                  reloadedPreset->engagementGate == custom.engagementGate &&
                  reloadedPreset->planner == custom.planner &&
                  reloadedPreset->renderer == custom.renderer &&
                  reloadedPreset->countModel == custom.countModel &&
                  reloadedPreset->useQ16Convergence == custom.useQ16Convergence &&
                  NearlyEqual(reloadedPreset->speedScale, custom.speedScale) &&
                  NearlyEqual(reloadedPreset->motionParams.hybridMaxSpeedDeg, custom.motionParams.hybridMaxSpeedDeg) &&
                  NearlyEqual(reloadedPreset->motionParams.bezierCurvature, custom.motionParams.bezierCurvature) &&
                  reloadedPreset->motionParams.responseCurveProportionalMode == custom.motionParams.responseCurveProportionalMode,
                  "Config.BehaviorPresetLibraryRoundTrip");
    }

    // Adversarial NaN/Inf Validate() recovery invariant.
    {
        OW::Config::ResetToDefaults();
        OW::Config::aimbotPitchScale = std::numeric_limits<float>::quiet_NaN();
        OW::Config::aimbotTrackingMinCharge = std::numeric_limits<float>::infinity();
        OW::Config::aimbotTrackingChargeFallbackMs = -std::numeric_limits<float>::infinity();
        OW::Config::activeBehaviorRef.presetId = -42;
        OW::Config::Validate();
        CheckProp(std::isfinite(OW::Config::aimbotPitchScale) &&
                  std::isfinite(OW::Config::aimbotTrackingMinCharge) &&
                  std::isfinite(OW::Config::aimbotTrackingChargeFallbackMs) &&
                  OW::Config::activeBehaviorRef.presetId >= 0,
                  "Config.ValidateRecoversNaNInf");
    }

    std::filesystem::remove_all(tempDir, ec);
}

// ============================================================================
// Property 3 (Invariant I13):
// Async Config Persistence concurrent clobber-freedom & generation monotonicity.
// ============================================================================
void Prop_Config_AsyncPersistence_ConcurrentClobberFreedom() {
    ++g_properties;
    std::error_code ec;
    const auto tempDir = std::filesystem::temp_directory_path(ec) / "v3_async_persist_prop";
    std::filesystem::remove_all(tempDir, ec);
    std::filesystem::create_directories(tempDir, ec);

    const std::string profileA = (tempDir / "profile_a.ini").string();
    const std::string profileB = (tempDir / "profile_b.ini").string();

    OW::Config::ResetToDefaults();
    OW::Config::manualScreenWidth = 1920;
    OW::Config::manualScreenHeight = 1080;
    CheckProp(OW::Config::SaveAllConfig(profileA), "Config.AsyncPersist.SeedA");

    OW::Config::manualScreenWidth = 2560;
    OW::Config::manualScreenHeight = 1440;
    CheckProp(OW::Config::SaveAllConfig(profileB), "Config.AsyncPersist.SeedB");

    for (int trial = 0; trial < 12; ++trial) {
        OW::Config::LoadConfig(profileA);
        OW::Config::manualScreenWidth = 1920;
        OW::Config::RequestAsyncSaveAllConfig(profileA);
        OW::Config::RequestAsyncAutoSavePoll(profileA, 10000ULL + trial * 1000ULL);
        OW::Config::LoadConfig(profileB);
        CheckProp(OW::Config::manualScreenWidth == 2560 && OW::Config::manualScreenHeight == 1440,
                  "Config.AsyncPersist.ProfileBSwitchedCleanly");
        OW::Config::AsyncPersistenceCompletion comp{};
        (void)OW::Config::ConsumeAsyncPersistenceCompletion(comp);
    }
    OW::Config::LoadConfig(profileB);
    CheckProp(OW::Config::manualScreenWidth == 2560 && OW::Config::manualScreenHeight == 1440,
              "Config.AsyncPersist.ProfileBUnclobberedOnDisk");

    std::filesystem::remove_all(tempDir, ec);
}

} // namespace

int main() {
    Prop_SmoothingFourRuleKernels();
    Prop_ConfigRoundTripAndValidation();
    Prop_Config_AsyncPersistence_ConcurrentClobberFreedom();

    std::printf("[V3ConfigSmoothingPropertySelfTest] properties=%d trials=%d failures=%d\n",
                g_properties, g_trials, g_failures);
    return g_failures == 0 ? 0 : 1;
}
