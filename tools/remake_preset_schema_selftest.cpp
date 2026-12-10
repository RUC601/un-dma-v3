// ============================================================================
// RemakePresetSchemaSelfTest (Phase 1 Verification Gate)
//
// Verifies:
//   1. Strong-reference BehaviorPreset synchronization across Aim Slot, Skill,
//      and Sequence consumers (single source of truth, zero stale half-copies).
//   2. Reference counting & delete protection (built-in presets protected,
//      in-use custom presets protected, unreferenced custom presets deletable).
//   3. Local overrides (BehaviorPresetRef::speedMultiplier & firePolicyOverride)
//      applied without mutating the shared preset library.
//   4. L3 Motion Kernel hard mutual exclusion: 4 orthogonal rule kernels
//      (HybridPid, Shuwu, ResponseCurve [curve + proportional mode], Bezier)
//      vs ABCurves 1kHz (Continuous / Static), plus NaN/Inf resilience.
//   5. Unified output convergence:
//      - UnAngle, EdSinePitch (exact ALGORITHM_LAB reference verification),
//        PurePixels (+ invalid fallback), AngleThenPixels two-stage switch;
//      - Q16ConvergenceQuantizer lossless accumulation, instant opposite-sign
//        residual clearing, target/session reset, and near-window monotonic
//        convergence anti-oscillation guard.
//   6. Clean-break config schema (`config_remake/`, `schemaVersion = 1`) atomic
//      persistence & round-trip equivalence (including schema rejection on bad version).
// ============================================================================

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef _SILENCE_CXX17_ITERATOR_BASE_CLASS_DEPRECATION_WARNING
#define _SILENCE_CXX17_ITERATOR_BASE_CLASS_DEPRECATION_WARNING
#endif

#include <Windows.h>

#include "Features/aim/Smoothing.hpp"
#include "Game/BehaviorPreset.hpp"
#include "Game/HeroSettings.hpp"
#include "Game/Overwatch.hpp"
#include "Utils/Config.hpp"
#include "config/BehaviorPresetJson.hpp"
#include "output/Quantization.hpp"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>
#include <string>
#include <vector>

namespace OW::Config {
void ResetToDefaults();
void Validate();
void LoadConfigForHero(const std::string& path, uint64_t heroId, uint64_t linkBase);
}

Memory::~Memory() {}
bool Memory::Read(uint64_t, void*, size_t) const { return false; }
namespace V2::Output {
int NormalizeLegacyDeviceId(int id) { return id < 0 ? 0 : id; }
}

namespace {

int g_checks = 0;
int g_failures = 0;

void Check(bool ok, const char* name) {
    ++g_checks;
    if (!ok) {
        ++g_failures;
        std::fprintf(stderr, "[RemakePresetSchemaSelfTest] FAIL: %s\n", name);
    }
}

bool NearlyEqual(float a, float b, float tol = 1e-3f) noexcept {
    return std::isfinite(a) && std::isfinite(b) && std::fabs(a - b) <= tol;
}

void TestStrongReferencesAndDeleteProtection() {
    OW::Config::ResetToDefaults();

    // Built-in presets exist and cannot be deleted.
    {
        OW::Config::ScopedConfigRead readScope;
        Check(OW::Config::Read_behaviorPresets().size() == static_cast<size_t>(OW::Remake::kBuiltInPresetCount),
              "BuiltIn.CountIs8");
    }
    Check(!OW::Config::CanDeleteBehaviorPreset(OW::Remake::kBuiltInPresetHitscanTrack),
          "BuiltIn.CannotDeleteHitscan");
    Check(!OW::Config::DeleteBehaviorPreset(OW::Remake::kBuiltInPresetHitscanTrack),
          "BuiltIn.DeleteRejected");

    // Create a custom shared preset.
    OW::Remake::BehaviorPreset custom{};
    custom.name = "Shared-Team-Preset";
    custom.behavior = OW::Remake::BehaviorKind::Tracking;
    custom.firePolicy = static_cast<int>(OW::FirePolicyType::TrackingWithHold);
    custom.speedScale = 80.0f;
    custom.engagementGate = OW::Remake::EngagementGateKind::Immediate;
    custom.planner = OW::Remake::TrajectoryPlannerKind::HybridPid;
    custom.renderer = OW::Remake::OutputRendererKind::Direct300HzQ16;
    custom.countModel = OW::Remake::CountConversionKind::EdSinePitch;
    custom.motionParams.hybridMaxSpeedDeg = 640.0f;
    const int customId = OW::Config::UpsertBehaviorPreset(custom);
    Check(customId >= OW::Remake::kBuiltInPresetCount, "Custom.CreatedWithValidId");
    Check(OW::Config::CountBehaviorPresetReferences(customId) == 0, "Custom.InitialRefCountZero");
    Check(OW::Config::CanDeleteBehaviorPreset(customId), "Custom.DeletableWhenUnreferenced");

    // Bind custom preset to:
    //  1) Soldier76 Aim Slot 0
    //  2) Ana sleep-dart Skill
    //  3) Ashe fire-pattern Sequence
    const uint64_t s76 = static_cast<uint64_t>(OW::eHero::HERO_SOLDIER76);
    const uint64_t ana = static_cast<uint64_t>(OW::eHero::HERO_ANA);
    const uint64_t ashe = static_cast<uint64_t>(OW::eHero::HERO_ASHE);

    OW::Config::HeroPreset aimSlot = OW::Config::GetHeroAimPresetOrDefault(s76, 0);
    aimSlot.behaviorRef = { customId };
    OW::Config::SetHeroAimPreset(s76, 0, aimSlot);

    OW::Config::HeroSkillSettings anaSkill = OW::Config::GetHeroSkillSettings(ana, "sleep-dart");
    anaSkill.tracking.behaviorRef = { customId };
    OW::Config::SetHeroSkillSettings(ana, "sleep-dart", anaSkill);

    OW::Config::HeroSkillSettings asheSeq = OW::Config::GetHeroSkillSettings(ashe, "fire-pattern");
    asheSeq.tracking.behaviorRef = { customId };
    OW::Config::SetHeroSkillSettings(ashe, "fire-pattern", asheSeq);

    Check(OW::Config::CountBehaviorPresetReferences(customId) == 3, "Custom.RefCountTracksAimSkillSequence");
    Check(!OW::Config::CanDeleteBehaviorPreset(customId), "Custom.CannotDeleteWhileReferenced");
    Check(!OW::Config::DeleteBehaviorPreset(customId), "Custom.DeleteRejectedWhileReferenced");

    // Verify all 3 consumers resolve exact single-source BehaviorPreset values.
    {
        const auto s76Resolved = OW::Config::ResolveBehaviorPreset(aimSlot.behaviorRef);
        const auto anaResolved = OW::Config::ResolveBehaviorPreset(anaSkill.tracking.behaviorRef);
        const auto asheResolved = OW::Config::ResolveBehaviorPreset(asheSeq.tracking.behaviorRef);

        Check(NearlyEqual(s76Resolved.speedScale, 80.0f) &&
              NearlyEqual(anaResolved.speedScale, 80.0f) &&
              NearlyEqual(asheResolved.speedScale, 80.0f),
              "StrongRef.ExactSpeedScaleInherited");
        Check(s76Resolved.firePolicy == static_cast<int>(OW::FirePolicyType::TrackingWithHold) &&
              anaResolved.firePolicy == static_cast<int>(OW::FirePolicyType::TrackingWithHold),
              "StrongRef.ExactFirePolicyInherited");
    }

    // Mutate the shared preset ONCE via UpsertBehaviorPreset -> all 3 consumers immediately observe the change!
    custom.id = customId;
    custom.speedScale = 125.0f;
    custom.planner = OW::Remake::TrajectoryPlannerKind::ResponseCurve;
    custom.bonePolicy.yRecenterTauMs = 15000.0f;
    Check(OW::Config::UpsertBehaviorPreset(custom) == customId, "StrongRef.UpsertInPlace");

    {
        const auto reloadedSlot = OW::Config::GetHeroAimPresetOrDefault(s76, 0);
        const auto reloadedAna = OW::Config::GetHeroSkillSettings(ana, "sleep-dart");
        const auto reloadedAshe = OW::Config::GetHeroSkillSettings(ashe, "fire-pattern");

        const auto effS76 = OW::Config::ResolveBehaviorPreset(reloadedSlot.behaviorRef);
        const auto effAna = OW::Config::ResolveBehaviorPreset(reloadedAna.tracking.behaviorRef);
        const auto effAshe = OW::Config::ResolveBehaviorPreset(reloadedAshe.tracking.behaviorRef);

        Check(effS76.planner == OW::Remake::TrajectoryPlannerKind::ResponseCurve &&
              effAna.planner == OW::Remake::TrajectoryPlannerKind::ResponseCurve &&
              effAshe.planner == OW::Remake::TrajectoryPlannerKind::ResponseCurve,
              "StrongRef.PlannerSyncAcrossAll3Consumers");
        Check(NearlyEqual(effS76.speedScale, 125.0f) &&
              NearlyEqual(effAna.speedScale, 125.0f) &&
              NearlyEqual(effAshe.speedScale, 125.0f),
              "StrongRef.SpeedSyncedLiveAcrossAll3Consumers");
        Check(NearlyEqual(effS76.bonePolicy.yRecenterTauMs, 15000.0f) &&
              NearlyEqual(effAna.bonePolicy.yRecenterTauMs, 15000.0f),
              "StrongRef.BonePolicySyncedLive");
    }

    // Boundary clamp on pure BehaviorPresetRef (presetId >= 0)
    {
        OW::Remake::BehaviorPresetRef negRef{ -7 };
        OW::Remake::NormalizeBehaviorPresetRef(negRef);
        Check(negRef.presetId == 0, "RefClamp.NegativePresetIdClampedToZero");
    }

    // Unbind all 3 references -> deletion must now succeed!
    aimSlot.behaviorRef.presetId = OW::Remake::kBuiltInPresetHitscanTrack;
    OW::Config::SetHeroAimPreset(s76, 0, aimSlot);
    anaSkill.tracking.behaviorRef.presetId = OW::Remake::kBuiltInPresetSkillProjectile;
    OW::Config::SetHeroSkillSettings(ana, "sleep-dart", anaSkill);
    asheSeq.tracking.behaviorRef.presetId = OW::Remake::kBuiltInPresetSequenceCombo;
    OW::Config::SetHeroSkillSettings(ashe, "fire-pattern", asheSeq);

    Check(OW::Config::CountBehaviorPresetReferences(customId) == 0, "Custom.RefCountReturnsToZero");
    Check(OW::Config::CanDeleteBehaviorPreset(customId), "Custom.CanDeleteAfterUnbind");

    // Global ("All") Aim preset binding must also be counted and block deletion.
    {
        OW::Config::HeroPreset sysAim = OW::Config::GetSystemHeroPreset();
        sysAim.behaviorRef = { customId };
        OW::Config::SetSystemAimPreset(sysAim);
        Check(OW::Config::CountBehaviorPresetReferences(customId) == 1, "Custom.GlobalAllAimRefCounted");
        Check(!OW::Config::CanDeleteBehaviorPreset(customId), "Custom.GlobalAllAimBlocksDelete");
        Check(!OW::Config::DeleteBehaviorPreset(customId), "Custom.GlobalAllAimDeleteRejected");

        sysAim.behaviorRef = { OW::Remake::kBuiltInPresetHitscanTrack };
        OW::Config::SetSystemAimPreset(sysAim);
        Check(OW::Config::CountBehaviorPresetReferences(customId) == 0, "Custom.GlobalAllAimUnboundRefZero");
        Check(OW::Config::CanDeleteBehaviorPreset(customId), "Custom.CanDeleteAfterGlobalUnbind");
    }

    Check(OW::Config::DeleteBehaviorPreset(customId), "Custom.DeleteSucceedsAfterUnbind");

    // Live runtime sync: >100% speed preservation (up to 300%), UpsertBehaviorPreset live global/store sync,
    // and 3-axis Humanizer sync (Direct300HzQ16, RendererOnly, NeuralContinuous, NeuralStaticTakeover).
    {
        OW::Remake::BehaviorPreset livePreset{};
        livePreset.name = "LiveSync-Test";
        livePreset.behavior = OW::Remake::BehaviorKind::Tracking;
        livePreset.speedScale = 150.0f;
        livePreset.engagementGate = OW::Remake::EngagementGateKind::Immediate;
        livePreset.planner = OW::Remake::TrajectoryPlannerKind::HybridPid;
        livePreset.renderer = OW::Remake::OutputRendererKind::Direct300HzQ16;
        const int liveId = OW::Config::UpsertBehaviorPreset(livePreset);
        Check(liveId >= OW::Remake::kBuiltInPresetCount, "LiveSync.CreatedPreset");

        OW::Config::HeroPreset s76Slot = OW::Config::GetHeroAimPresetOrDefault(s76, 0);
        s76Slot.behaviorRef = { liveId };
        OW::Config::SetHeroAimPreset(s76, 0, s76Slot);
        OW::Config::LoadConfigForHero("", s76, 0);

        {
            OW::Config::ScopedConfigRead readScope;
            Check(NearlyEqual(OW::Config::View_Smooth(), 150.0f), "LiveSync.SpeedAbove100NotClamped");
            Check(OW::Config::View_aimMethod() == 0, "LiveSync.RuleMethodHybridPid");
            Check(OW::Config::humanizerMotionMode == OW::Config::kHumanizerMotionOff,
                  "LiveSync.HumanizerOffForDirectQ16");
        }

        // Switch renderer to AbCurves1kHzGru while keeping HybridPid -> RendererOnly!
        livePreset.id = liveId;
        livePreset.renderer = OW::Remake::OutputRendererKind::AbCurves1kHzGru;
        Check(OW::Config::UpsertBehaviorPreset(livePreset) == liveId, "LiveSync.UpsertToRendererOnly");
        {
            OW::Config::ScopedConfigRead readScope;
            Check(OW::Config::humanizerMotionMode == OW::Config::kHumanizerMotionRendererOnly &&
                  OW::Config::View_aimMethod() == 0,
                  "LiveSync.HumanizerRendererOnlyForRulePlusGru");
        }

        // Switch preset in-place to Neural Static + 75% speed -> globals & stored slot sync immediately.
        livePreset.speedScale = 75.0f;
        livePreset.engagementGate = OW::Remake::EngagementGateKind::InitiationTakeover;
        livePreset.planner = OW::Remake::TrajectoryPlannerKind::AbCurvesNeural;
        livePreset.renderer = OW::Remake::OutputRendererKind::AbCurves1kHzGru;
        livePreset.abCurvesCommitMs = 8u;
        livePreset.abCurvesStaticMicroThresholdDeg = 0.72f;
        Check(OW::Config::UpsertBehaviorPreset(livePreset) == liveId, "LiveSync.UpsertToAbCurvesStatic");
        {
            OW::Config::ScopedConfigRead readScope;
            Check(NearlyEqual(OW::Config::View_Smooth(), 75.0f), "LiveSync.ActiveSmoothSyncedLive");
            Check(OW::Config::humanizerMotionMode == OW::Config::kHumanizerMotionAbCurvesStatic &&
                  OW::Config::humanizerCommitmentMs == 8u &&
                  NearlyEqual(OW::Config::humanizerStaticMicroAdjustThresholdDeg, 0.72f),
                  "LiveSync.HumanizerSyncedFromNeuralStatic");
        }
        OW::Config::HeroSlotPreset syncedSlot{};
        Check(OW::Config::TryGetHeroAimSlot(s76, 0, syncedSlot) &&
              NearlyEqual(syncedSlot.preset.smooth, 75.0f),
              "LiveSync.StoredHeroSlotReprojectedLive");

        // Hot-switch same preset from Neural Static -> Neural Continuous -> Neural Static (new thresholds).
        livePreset.engagementGate = OW::Remake::EngagementGateKind::Immediate;
        Check(OW::Config::UpsertBehaviorPreset(livePreset) == liveId, "LiveSync.UpsertStaticToContinuous");
        {
            OW::Config::ScopedConfigRead readScope;
            Check(OW::Config::humanizerMotionMode == OW::Config::kHumanizerMotionAbCurvesContinuous &&
                  OW::Config::humanizerCommitmentMs == 8u,
                  "LiveSync.HumanizerSwitchedToContinuous");
        }

        livePreset.engagementGate = OW::Remake::EngagementGateKind::InitiationTakeover;
        livePreset.abCurvesStaticMinSpeedDegPerSec = 31.0f;
        livePreset.abCurvesStaticAlignThreshold = 0.84f;
        livePreset.abCurvesStaticTakeoverFovDeg = 17.5f;
        livePreset.abCurvesStaticMicroHandsOff = false;
        livePreset.abCurvesStaticMicroThresholdDeg = 1.10f;
        Check(OW::Config::UpsertBehaviorPreset(livePreset) == liveId, "LiveSync.UpsertContinuousBackToStatic");
        {
            OW::Config::ScopedConfigRead readScope;
            Check(OW::Config::humanizerMotionMode == OW::Config::kHumanizerMotionAbCurvesStatic &&
                  NearlyEqual(OW::Config::humanizerStaticMinSpeedDegPerSec, 31.0f) &&
                  NearlyEqual(OW::Config::humanizerStaticAlignmentThreshold, 0.84f) &&
                  NearlyEqual(OW::Config::humanizerStaticTakeoverFovDeg, 17.5f) &&
                  !OW::Config::humanizerStaticMicroAdjustHandsOff &&
                  NearlyEqual(OW::Config::humanizerStaticMicroAdjustThresholdDeg, 1.10f),
                  "LiveSync.HumanizerSwitchedBackToStaticWithThresholds");
        }

        // Switch preset back to ResponseCurve + Direct300HzQ16 -> Humanizer turns OFF immediately and aimMethod becomes 1.
        livePreset.engagementGate = OW::Remake::EngagementGateKind::Immediate;
        livePreset.planner = OW::Remake::TrajectoryPlannerKind::ResponseCurve;
        livePreset.renderer = OW::Remake::OutputRendererKind::Direct300HzQ16;
        Check(OW::Config::UpsertBehaviorPreset(livePreset) == liveId, "LiveSync.UpsertBackToResponseCurve");
        {
            OW::Config::ScopedConfigRead readScope;
            Check(OW::Config::humanizerMotionMode == OW::Config::kHumanizerMotionOff &&
                  OW::Config::View_aimMethod() == 1,
                  "LiveSync.HumanizerDisabledAndResponseCurveSelected");
        }

        s76Slot.behaviorRef = { OW::Remake::kBuiltInPresetHitscanTrack };
        OW::Config::SetHeroAimPreset(s76, 0, s76Slot);
        OW::Config::LoadConfigForHero("", s76, 0);
        Check(OW::Config::DeleteBehaviorPreset(liveId), "LiveSync.CleanupDeleted");
    }
}

void TestMotionKernelMutualExclusionAndRuleKernels() {
    // Orthogonal 3-axis planner helpers: 3 rule planners (0..2) vs AbCurvesNeural (3).
    for (int k = 0; k < OW::Remake::kTrajectoryPlannerKindCount; ++k) {
        const auto kind = OW::Remake::ClampTrajectoryPlannerKind(k);
        const bool isRule = OW::Remake::IsRulePlanner(kind);
        const bool isAbc = OW::Remake::IsAbCurvesNeuralPlanner(kind);
        Check(isRule != isAbc, "Planner.RuleVsNeuralXOR");
        if (k < OW::Remake::kRulePlannerCount) {
            Check(isRule && OW::Remake::RulePlannerIndex(kind) == k, "Planner.RuleIndexMatches");
        } else {
            Check(isAbc && OW::Remake::RulePlannerIndex(kind) == -1, "Planner.NeuralHasNoRuleIndex");
        }
    }

    // Normalizing a rule-planner preset locks motionParams.method to that planner.
    {
        OW::Remake::BehaviorPreset p{};
        p.planner = OW::Remake::TrajectoryPlannerKind::Bezier;
        p.motionParams.method = 0; // mismatched on purpose
        OW::Remake::NormalizeBehaviorPreset(p);
        Check(p.motionParams.method == OW::Remake::RulePlannerIndex(OW::Remake::TrajectoryPlannerKind::Bezier),
              "Planner.RuleNormalizesMotionMethod");
    }

    // Neural planner preset preserves fallback rule planner in motionParams.method (0..2).
    {
        OW::Remake::BehaviorPreset p{};
        p.engagementGate = OW::Remake::EngagementGateKind::InitiationTakeover;
        p.planner = OW::Remake::TrajectoryPlannerKind::AbCurvesNeural;
        p.renderer = OW::Remake::OutputRendererKind::AbCurves1kHzGru;
        p.motionParams.method = OW::Remake::RulePlannerIndex(OW::Remake::TrajectoryPlannerKind::ResponseCurve);
        p.abCurvesCommitMs = 17u; // invalid -> snaps to 16
        OW::Remake::NormalizeBehaviorPreset(p);
        Check(p.UsesAbCurvesNeuralPlanner() &&
              p.UsesStaticTakeover() &&
              p.UsesAbCurves1kHzRenderer() &&
              p.motionParams.method == 1 &&
              p.abCurvesCommitMs == 16u &&
              NearlyEqual(p.abCurvesStaticMicroThresholdDeg, 0.85f),
              "Planner.NeuralFallbackAndDefaults");
    }

    // All 3 rule planners (0=HybridPid, 1=ResponseCurve, 2=Bezier) advance toward target and stay finite.
    const OW::Vector3 local(0.0f, 0.0f, 0.0f);
    const OW::Vector3 target(0.06f, 0.14f, 0.0f);
    for (int method = 0; method < OW::Remake::kRulePlannerCount; ++method) {
        OW::ResetAimSmoothingState();
        OW::AimPlan::Motion m{};
        m.method = method;
        m.angularSpeedScale = 100.0f;
        m.responseCurveProportionalMode = false;
        OW::Config::selectedAimSample = static_cast<uint64_t>(method + 1) * 100000ULL;
        OW::Vector3 cur = OW::SmoothDispatchRuleKernel(local, target, 1.0f, m, 15.0f, 1.0f / 144.0f);
        OW::Config::selectedAimSample += 6944ULL;
        const OW::Vector3 out = OW::SmoothDispatchRuleKernel(cur, target, 1.0f, m, 15.0f, 1.0f / 144.0f);
        Check(std::isfinite(out.X) && std::isfinite(out.Y) && std::isfinite(out.Z),
              "RulePlanner.OutputFinite");
        Check((out - local).Size() > 1e-6f && out.DistTo(target) < local.DistTo(target) + 1e-4f,
              "RulePlanner.AdvancesTowardTarget");
    }

    // ResponseCurve proportional mode (AimKoi) produces distinct finite proportional output.
    {
        OW::ResetAimSmoothingState();
        OW::AimPlan::Motion curveM{};
        curveM.method = 1;
        curveM.responseCurveProportionalMode = false;
        curveM.responseCurve = OW::AimResponseCurve::Preset(1); // ease-in-out
        const OW::Vector3 outCurve = OW::SmoothDispatchRuleKernel(local, target, 0.5f, curveM, 15.0f, 1.0f / 144.0f);

        OW::ResetAimSmoothingState();
        OW::AimPlan::Motion propM = curveM;
        propM.responseCurveProportionalMode = true;
        OW::Config::selectedAimSample = 50000ULL;
        const OW::Vector3 outProp = OW::SmoothDispatchRuleKernel(local, target, 0.5f, propM, 15.0f, 1.0f / 144.0f);

        Check(std::isfinite(outCurve.X) && std::isfinite(outProp.X) &&
              (outProp - local).Size() > 1e-6f &&
              outCurve.DistTo(outProp) > 1e-5f,
              "RulePlanner.ResponseCurveProportionalModeDistinct");
    }
}

void TestCountModelsAndQ16Convergence() {
    constexpr float kDegToRad = 3.14159265358979323846f / 180.0f;

    // 1. UN Angle conversion
    {
        OW::Vector2 counts{};
        const bool ok = OW::ConvertUnAngleToCounts(0.10f, 0.20f, 500.0f, 400.0f, 1.5f, counts);
        Check(ok && NearlyEqual(counts.X, -100.0f, 1e-3f) && NearlyEqual(counts.Y, 60.0f, 1e-3f),
              "CountModel.UnAngleExact");
    }

    // 2. ED Sine Pitch conversion (exact reference values from ALGORITHM_LAB.zh-CN.md):
    //    5 deg pitch delta at 0 deg with 100 counts/dir -> 8.715574
    //    5 deg pitch delta at 60 deg with 100 counts/dir -> 4.028238
    {
        OW::Vector2 countsAt0{};
        OW::Vector2 countsAt60{};
        const bool ok0 = OW::ConvertEdSinePitchToCounts(
            0.0f, 5.0f * kDegToRad, 0.1f, 500.0f, 100.0f, 1.0f, countsAt0);
        const bool ok60 = OW::ConvertEdSinePitchToCounts(
            60.0f * kDegToRad, 5.0f * kDegToRad, 0.1f, 500.0f, 100.0f, 1.0f, countsAt60);
        Check(ok0 && NearlyEqual(countsAt0.X, -50.0f, 1e-3f) && NearlyEqual(countsAt0.Y, 8.715574f, 1e-4f),
              "CountModel.EdSinePitchAt0DegMatchesReference");
        Check(ok60 && NearlyEqual(countsAt60.X, -50.0f, 1e-3f) && NearlyEqual(countsAt60.Y, 4.028238f, 1e-4f),
              "CountModel.EdSinePitchAt60DegMatchesReference");

        // Polar clamp safety at +90 deg
        OW::Vector2 countsPole{};
        const bool okPole = OW::ConvertEdSinePitchToCounts(
            89.0f * kDegToRad, 10.0f * kDegToRad, 0.0f, 500.0f, 100.0f, 1.0f, countsPole);
        Check(okPole && std::isfinite(countsPole.Y) && countsPole.Y >= 0.0f && countsPole.Y < 0.05f,
              "CountModel.EdSinePitchPolarClampSafe");
    }

    // 3. PurePixels & AngleThenPixels two-stage conversion
    {
        OW::Vector2 outFar{};
        OW::Vector2 outNear{};
        OW::Vector2 outNearFallback{};
        bool usedPxFar = true, usedPxNear = false, usedPxFallback = true;

        const bool okFar = OW::ConvertAngleThenPixelsToCounts(
            8.0f, 2.5f, 0.10f, 0.20f, 500.0f, 500.0f, 1.0f,
            OW::Vector2(40.0f, -20.0f), OW::Vector2(1.0f, 1.0f), 5.0f, outFar, &usedPxFar);
        Check(okFar && !usedPxFar && NearlyEqual(outFar.X, -100.0f, 1e-3f),
              "CountModel.AngleThenPixelsUsesAngleFar");

        const bool okNear = OW::ConvertAngleThenPixelsToCounts(
            1.2f, 2.5f, 0.10f, 0.20f, 500.0f, 500.0f, 1.0f,
            OW::Vector2(12.0f, -6.0f), OW::Vector2(2.0f, 2.0f), 5.0f, outNear, &usedPxNear);
        Check(okNear && usedPxNear && NearlyEqual(outNear.X, -24.0f, 1e-3f) && NearlyEqual(outNear.Y, 12.0f, 1e-3f),
              "CountModel.AngleThenPixelsSwitchesToPixelsNear");

        // Invalid pixel calibration falls back cleanly to UnAngle even inside fine window.
        const bool okFallback = OW::ConvertAngleThenPixelsToCounts(
            1.0f, 2.5f, 0.10f, 0.20f, 500.0f, 500.0f, 1.0f,
            OW::Vector2(12.0f, -6.0f), OW::Vector2(0.0f, 0.0f), 5.0f, outNearFallback, &usedPxFallback);
        Check(okFallback && !usedPxFallback && NearlyEqual(outNearFallback.X, -100.0f, 1e-3f),
              "CountModel.AngleThenPixelsInvalidFallbackToUnAngle");
    }

    // 4. Q16ConvergenceQuantizer lossless accumulation (zero sub-count loss)
    {
        OW::Q16ConvergenceState st{};
        int sumX = 0, sumY = 0;
        for (int i = 0; i < 4; ++i) {
            const auto r = OW::Q16ConvergenceQuantizer::Quantize(0.25f, -0.25f, 0.0f, 0.0f, st, false);
            sumX += r.countX;
            sumY += r.countY;
        }
        Check(sumX == 1 && sumY == -1 && st.residualQ16X == 0 && st.residualQ16Y == 0,
              "Q16.LosslessQuarterCountsExact");

        // 800 ticks of 1/8 count -> exact binary fraction == 100 with zero residual
        OW::Q16ConvergenceQuantizer::Reset(st);
        int sumEighth = 0;
        for (int i = 0; i < 800; ++i) {
            const auto r = OW::Q16ConvergenceQuantizer::Quantize(0.125f, 0.0f, 0.0f, 0.0f, st, false);
            sumEighth += r.countX;
        }
        Check(sumEighth == 100 && st.residualQ16X == 0, "Q16.Lossless800xOneEighthExact100");

        // 300 ticks of 1/3 count -> Q16 fixed-point conserves within 0.005 counts (vs naive int truncation = 0)
        OW::Q16ConvergenceQuantizer::Reset(st);
        int sumThird = 0;
        for (int i = 0; i < 300; ++i) {
            const auto r = OW::Q16ConvergenceQuantizer::Quantize(1.0f / 3.0f, 0.0f, 0.0f, 0.0f, st, false);
            sumThird += r.countX;
        }
        const double totalThird = static_cast<double>(sumThird) +
                                  static_cast<double>(st.residualQ16X) / 65536.0;
        Check(sumThird >= 99 && std::fabs(totalThird - 100.0) < 0.005, "Q16.Lossless300xOneThirdConserved");
    }

    // 5. Q16ConvergenceQuantizer instant opposite-sign residual clearing
    {
        OW::Q16ConvergenceState st{};
        // Build +0.9 count residual
        (void)OW::Q16ConvergenceQuantizer::Quantize(0.9f, 0.0f, 0.0f, 0.0f, st, false);
        Check(st.residualQ16X > 50000, "Q16.PositiveResidualAccumulated");
        // Flip direction to -0.2: opposite-sign +0.9 must clear IMMEDIATELY so residual is -0.2, not +0.7!
        const auto rFlip = OW::Q16ConvergenceQuantizer::Quantize(-0.2f, 0.0f, 0.0f, 0.0f, st, false);
        Check(rFlip.countX == 0 && st.residualQ16X < 0 && st.residualQ16X > -20000,
              "Q16.OppositeSignResidualClearedImmediately");
    }

    // 6. Q16ConvergenceQuantizer near-window monotonic convergence anti-oscillation guard
    {
        OW::Q16ConvergenceState st{};
        // Remaining error is +1.2 counts; ask for +2.8 counts -> must clamp monotonically to <= 1 count!
        const auto r1 = OW::Q16ConvergenceQuantizer::Quantize(
            2.8f, 0.0f, 0.0f, 0.0f, st, false, 1.2f, 0.0f, 4.0f);
        Check(r1.countX == 1 && r1.nearWindowClamped && st.residualQ16X == 0,
              "Q16.NearWindowClampsOvershootToFloor");

        // Remaining error < 0.5 counts (+0.3) -> must emit 0 (prevent +/-1 ping-pong oscillation)
        const auto r2 = OW::Q16ConvergenceQuantizer::Quantize(
            0.8f, 0.0f, 0.0f, 0.0f, st, false, 0.3f, 0.0f, 4.0f);
        Check(r2.countX == 0 && r2.nearWindowClamped,
              "Q16.NearWindowPreventsSubHalfCountPingPong");

        // Even with forceNonZero=true, near-window sub-0.5 count error MUST NOT force a +/-1 oscillation pulse.
        OW::Q16ConvergenceQuantizer::Reset(st);
        const auto rForceBlocked = OW::Q16ConvergenceQuantizer::Quantize(
            0.25f, 0.0f, 0.25f, 0.0f, st, true, 0.25f, 0.0f, 4.0f);
        Check(rForceBlocked.countX == 0 && rForceBlocked.countY == 0 &&
              !rForceBlocked.forcedMinimumStep && rForceBlocked.nearWindowClamped,
              "Q16.ForceNonZeroRespectsNearWindowSubHalfGuard");

        // Opposite-direction candidate with forceNonZero=true inside near-window must also stay blocked.
        const auto rForceOpp = OW::Q16ConvergenceQuantizer::Quantize(
            -0.3f, 0.0f, -0.3f, 0.0f, st, true, 1.5f, 0.0f, 4.0f);
        Check(rForceOpp.countX == 0 && !rForceOpp.forcedMinimumStep && rForceOpp.nearWindowClamped,
              "Q16.ForceNonZeroBlocksOppositeSignInNearWindow");

        // When remaining error >= 0.5 counts and aligned, forceNonZero still emits a monotonic +1 step.
        OW::Q16ConvergenceQuantizer::Reset(st);
        const auto rForceAllowed = OW::Q16ConvergenceQuantizer::Quantize(
            0.25f, 0.0f, 0.25f, 0.0f, st, true, 0.75f, 0.0f, 4.0f);
        Check(rForceAllowed.countX == 1 && rForceAllowed.forcedMinimumStep,
              "Q16.ForceNonZeroAllowsMonotonicStepWhenRemGeHalf");

        // PopulateQuantizationOptionsFromPreset wires countModel, Q16 flag, pitch, and EdSinePitch remaining counts.
        {
            OW::Remake::BehaviorPreset edPreset{};
            edPreset.countModel = OW::Remake::CountConversionKind::EdSinePitch;
            edPreset.useQ16Convergence = false;
            edPreset.angleThenPixelsWindowDeg = 3.25f;
            OW::MouseMoveQuantizationOptions opts{};
            const OW::Vector3 remRad(5.0f * kDegToRad, 0.1f, 0.0f);
            OW::PopulateQuantizationOptionsFromPreset(opts, edPreset, 60.0f * kDegToRad, &remRad, 500.0f, 100.0f, 1.0f);
            Check(opts.conversionModel == OW::MouseMoveConversionModel::EdSinePitch &&
                  !opts.useQ16Convergence &&
                  NearlyEqual(opts.currentPitchRad, 60.0f * kDegToRad, 1e-4f) &&
                  NearlyEqual(opts.angleThenPixelsWindowDeg, 3.25f, 1e-4f) &&
                  NearlyEqual(opts.remainingErrorCountsX, -50.0f, 1e-3f) &&
                  NearlyEqual(opts.remainingErrorCountsY, 4.028238f, 1e-4f),
                  "Quantization.PopulateOptionsFromPresetWiresEdSinePitch");
        }

        // Session/target reset clears Q16 residuals
        (void)OW::Q16ConvergenceQuantizer::Quantize(0.75f, -0.75f, 0.0f, 0.0f, st, false);
        const bool reset1 = OW::Q16ConvergenceQuantizer::Prepare(st, 1, 1, 100);
        Check(reset1 && st.residualQ16X == 0 && st.residualQ16Y == 0, "Q16.PrepareResetsOnTargetChange");
        const bool reset2 = OW::Q16ConvergenceQuantizer::Prepare(st, 1, 1, 100);
        Check(!reset2, "Q16.PrepareNoOpWhenUnchanged");
    }

    // 7. Adversarial NaN/Inf inputs never poison Q16 state
    {
        OW::Q16ConvergenceState st{};
        const auto rNan = OW::Q16ConvergenceQuantizer::Quantize(
            std::numeric_limits<float>::quiet_NaN(),
            std::numeric_limits<float>::infinity(),
            -std::numeric_limits<float>::infinity(),
            std::numeric_limits<float>::quiet_NaN(),
            st, true);
        Check(rNan.countX == 0 && rNan.countY == 0 &&
              st.residualQ16X > -OW::Q16ConvergenceQuantizer::kQ16Scale &&
              st.residualQ16X < OW::Q16ConvergenceQuantizer::kQ16Scale,
              "Q16.AdversarialNaNInfSafe");
    }
}

void TestCleanBreakSchemaAndPersistence() {
    // ConfigDirectoryPath points to independent `config_remake` folder.
    const std::string cfgDir = OW::Config::ConfigDirectoryPath();
    Check(cfgDir.size() >= 13 && cfgDir.substr(cfgDir.size() - 13) == "config_remake",
          "Schema.ConfigDirectoryIsConfigRemake");

    // BehaviorPresetJson rejects wrong schemaVersion.
    {
        std::vector<OW::Remake::BehaviorPreset> badOut;
        int parsedVersion = 0;
        const bool okBad = OW::Config::BehaviorPresetJson::DecodeLibrary(
            R"({"schemaVersion":999,"presets":[]})", badOut, &parsedVersion, false);
        Check(!okBad && parsedVersion == 999, "Schema.RejectsUnsupportedSchemaVersion");
    }

    // Built-in preservation at max capacity + duplicate dedup + forged builtIn=true sanitization.
    {
        std::ostringstream bigJson;
        bigJson << R"({"schemaVersion":)" << OW::Remake::kRemakeSchemaVersion << R"(,"presets":[)";
        bool first = true;
        // Emit 10 duplicates of id=50 with forged builtIn=true, plus 96 unique custom IDs 10..105 (no built-ins 0..7).
        for (int dup = 0; dup < 10; ++dup) {
            if (!first) bigJson << ",";
            first = false;
            bigJson << R"({"id":50,"name":"ForgedBuiltIn","builtIn":true})";
        }
        for (int cid = 10; cid < 106; ++cid) {
            bigJson << R"(,{"id":)" << cid << R"(,"name":"Custom)" << cid << R"(","builtIn":true})";
        }
        bigJson << "]}";

        std::vector<OW::Remake::BehaviorPreset> decoded;
        Check(OW::Config::BehaviorPresetJson::DecodeLibrary(bigJson.str(), decoded, nullptr, true),
              "Schema.DecodeExcessCustomsSucceeds");
        Check(decoded.size() == static_cast<size_t>(OW::Remake::kMaxBehaviorPresets),
              "Schema.CappedAtMaxPresets");
        bool allBuiltInsPresent = true;
        for (int bid = 0; bid < OW::Remake::kBuiltInPresetCount; ++bid) {
            const auto it = std::find_if(decoded.begin(), decoded.end(),
                                         [bid](const auto& x) { return x.id == bid; });
            if (it == decoded.end() || !it->builtIn)
                allBuiltInsPresent = false;
        }
        Check(allBuiltInsPresent, "Schema.AllBuiltInsPreservedAtCapacity");
        const auto custom50 = std::find_if(decoded.begin(), decoded.end(),
                                           [](const auto& x) { return x.id == 50; });
        Check(custom50 != decoded.end() && !custom50->builtIn,
              "Schema.CustomForgedBuiltInFlagCleared");
    }

    // Full SaveAllConfig -> ResetToDefaults -> LoadConfig round-trip in isolated temp directory.
    std::error_code ec;
    const auto tempDir = std::filesystem::temp_directory_path(ec) / "remake_preset_schema_selftest";
    std::filesystem::remove_all(tempDir, ec);
    std::filesystem::create_directories(tempDir, ec);
    const std::string iniPath = (tempDir / "config.ini").string();
    const std::string presetPath = OW::Config::BehaviorPresetsPath(iniPath);

    OW::Config::ResetToDefaults();
    OW::Remake::BehaviorPreset p{};
    p.name = "Zarya-Beam-Test";
    p.behavior = OW::Remake::BehaviorKind::Tracking;
    p.engagementGate = OW::Remake::EngagementGateKind::Immediate;
    p.planner = OW::Remake::TrajectoryPlannerKind::AbCurvesNeural;
    p.renderer = OW::Remake::OutputRendererKind::AbCurves1kHzGru;
    p.countModel = OW::Remake::CountConversionKind::AngleThenPixels;
    p.useQ16Convergence = true;
    p.bonePolicy.yRecenterTauMs = 24000.0f;
    p.switchingFeel.rampInAutoMs = 190.0f;
    p.tailMotion.postReleaseDurationMs = 48.0f;
    p.tactical.shoulderPeekMaxExposure = 0.33f;
    p.abCurvesCommitMs = 8u;
    const int id = OW::Config::UpsertBehaviorPreset(p);
    Check(id >= OW::Remake::kBuiltInPresetCount, "Persist.CreatedCustomPreset");

    const uint64_t zarya = static_cast<uint64_t>(OW::eHero::HERO_ZARYA);
    OW::Config::HeroPreset slot = OW::Config::GetHeroAimPresetOrDefault(zarya, 0);
    slot.behaviorRef = { id };
    slot.trackingMinCharge = 45.0f;
    slot.trackingChargeFallbackMs = 600.0f;
    OW::Config::SetHeroAimPreset(zarya, 0, slot);

    Check(OW::Config::SaveAllConfig(iniPath), "Persist.SaveAllConfigSucceeded");
    Check(std::filesystem::exists(presetPath), "Persist.BehaviorPresetsJsonCreated");

    OW::Config::ResetToDefaults();
    Check(OW::Config::LoadConfig(iniPath) == OW::Config::ConfigLoadResult::Loaded,
          "Persist.LoadConfigSucceeded");

    {
        OW::Config::ScopedConfigRead readScope;
        const auto* loaded = OW::Config::FindBehaviorPreset(id);
        Check(loaded != nullptr &&
              loaded->name == "Zarya-Beam-Test" &&
              loaded->engagementGate == OW::Remake::EngagementGateKind::Immediate &&
              loaded->planner == OW::Remake::TrajectoryPlannerKind::AbCurvesNeural &&
              loaded->renderer == OW::Remake::OutputRendererKind::AbCurves1kHzGru &&
              loaded->countModel == OW::Remake::CountConversionKind::AngleThenPixels &&
              loaded->useQ16Convergence &&
              loaded->abCurvesCommitMs == 8u &&
              NearlyEqual(loaded->bonePolicy.yRecenterTauMs, 24000.0f) &&
              NearlyEqual(loaded->switchingFeel.rampInAutoMs, 190.0f) &&
              NearlyEqual(loaded->tailMotion.postReleaseDurationMs, 48.0f) &&
              NearlyEqual(loaded->tactical.shoulderPeekMaxExposure, 0.33f),
              "Persist.BehaviorPresetRoundTripAllNestedStructs");
    }

    OW::Config::HeroSlotPreset loadedSlot{};
    Check(OW::Config::TryGetHeroAimSlot(zarya, 0, loadedSlot) &&
          loadedSlot.preset.behaviorRef.presetId == id &&
          NearlyEqual(loadedSlot.preset.trackingMinCharge, 45.0f) &&
          NearlyEqual(loadedSlot.preset.trackingChargeFallbackMs, 600.0f),
          "Persist.HeroSlotBehaviorRefAndTrackingChargeRoundTrip");

    // Corrupt behavior_presets.json MUST fail load and preserve original file on disk (never clobbered by save/autosave).
    {
        const std::string savedValidCopy = [&]() {
            std::ifstream in(presetPath, std::ios::binary);
            std::ostringstream ss;
            ss << in.rdbuf();
            return ss.str();
        }();
        const std::string corruptPayload = R"({"schemaVersion":1,"presets":[BROKEN_JSON)";
        {
            std::ofstream out(presetPath, std::ios::binary | std::ios::trunc);
            out << corruptPayload;
        }
        Check(OW::Config::LoadConfig(iniPath) == OW::Config::ConfigLoadResult::Failed,
              "Persist.CorruptBehaviorPresetsFailsLoad");
        Check(!OW::Config::SaveAllConfig(iniPath),
              "Persist.SaveAllBlockedAfterCorruptPresetsLoad");
        Check(OW::Config::PollAutoSave(iniPath, 999999ULL, true) == OW::Config::AutoSaveResult::Failed,
              "Persist.AutoSaveBlockedAfterCorruptPresetsLoad");
        {
            std::ifstream in(presetPath, std::ios::binary);
            std::ostringstream ss;
            ss << in.rdbuf();
            Check(ss.str() == corruptPayload, "Persist.CorruptBehaviorPresetsPreservedOnDisk");
        }
        // Restore valid file -> reload clears failed-load guard and save/autosave work again.
        {
            std::ofstream out(presetPath, std::ios::binary | std::ios::trunc);
            out << savedValidCopy;
        }
        Check(OW::Config::LoadConfig(iniPath) == OW::Config::ConfigLoadResult::Loaded,
              "Persist.ReloadAfterRestoreClearsGuard");
        Check(OW::Config::SaveAllConfig(iniPath),
              "Persist.SaveAllRestoredAfterValidReload");
    }

    std::filesystem::remove_all(tempDir, ec);
}

void TestDefaultBehaviorPresetSuite() {
    using namespace OW::Remake;
    const auto presets = MakeBuiltInBehaviorPresets();
    Check(presets.size() == static_cast<size_t>(kBuiltInPresetCount), "DefaultSuite.CountIs8");

    for (int id = 0; id < kBuiltInPresetCount; ++id) {
        Check(presets[static_cast<size_t>(id)].id == id, "DefaultSuite.SequentialId");
        Check(presets[static_cast<size_t>(id)].builtIn, "DefaultSuite.MarkedBuiltIn");
        Check(!presets[static_cast<size_t>(id)].name.empty(), "DefaultSuite.NonEmptyName");

        BehaviorPreset byId{};
        Check(MakeBuiltInBehaviorPresetById(id, byId), "DefaultSuite.LookupByIdSucceeds");
        Check(byId == presets[static_cast<size_t>(id)], "DefaultSuite.LookupMatchesFactory");

        const char* enSummary = BuiltInBehaviorPresetSummary(id, false);
        const char* zhSummary = BuiltInBehaviorPresetSummary(id, true);
        Check(enSummary && enSummary[0] != '\0', "DefaultSuite.SummaryEnNonEmpty");
        Check(zhSummary && zhSummary[0] != '\0', "DefaultSuite.SummaryZhNonEmpty");
    }

    BehaviorPreset invalid{};
    Check(!MakeBuiltInBehaviorPresetById(-1, invalid), "DefaultSuite.InvalidNegIdReturnsFalse");
    Check(!MakeBuiltInBehaviorPresetById(kBuiltInPresetCount, invalid), "DefaultSuite.InvalidHighIdReturnsFalse");

    // Verify key 3-axis tuned invariants across all 8 built-in presets.
    Check(presets[kBuiltInPresetHitscanTrack].behavior == BehaviorKind::Tracking &&
          presets[kBuiltInPresetHitscanTrack].engagementGate == EngagementGateKind::Immediate &&
          presets[kBuiltInPresetHitscanTrack].planner == TrajectoryPlannerKind::HybridPid &&
          presets[kBuiltInPresetHitscanTrack].renderer == OutputRendererKind::AbCurves1kHzGru &&
          presets[kBuiltInPresetHitscanTrack].bonePolicy.continuousAnchorEnabled &&
          presets[kBuiltInPresetHitscanTrack].tailMotion.postReleaseEnabled &&
          !presets[kBuiltInPresetHitscanTrack].tailMotion.postFireEnabled,
          "DefaultSuite.HitscanTrackLegitTuned");

    Check(presets[kBuiltInPresetBeamTrack].behavior == BehaviorKind::Tracking &&
          presets[kBuiltInPresetBeamTrack].planner == TrajectoryPlannerKind::HybridPid &&
          presets[kBuiltInPresetBeamTrack].renderer == OutputRendererKind::AbCurves1kHzGru &&
          presets[kBuiltInPresetBeamTrack].bonePolicy.lowerBodyPassiveCatch &&
          presets[kBuiltInPresetBeamTrack].bonePolicy.yRecenterTauMs >= 20000.0f,
          "DefaultSuite.BeamTrackAdhesionTuned");

    Check(presets[kBuiltInPresetSniperFlick].behavior == BehaviorKind::Flick &&
          presets[kBuiltInPresetSniperFlick].planner == TrajectoryPlannerKind::Bezier &&
          presets[kBuiltInPresetSniperFlick].renderer == OutputRendererKind::AbCurves1kHzGru &&
          presets[kBuiltInPresetSniperFlick].motionParams.bezierSpeed >= 100.0f &&
          presets[kBuiltInPresetSniperFlick].bonePolicy.excludeLimbsByDefault &&
          presets[kBuiltInPresetSniperFlick].bonePolicy.allowLimbsOnLeakShot &&
          presets[kBuiltInPresetSniperFlick].tailMotion.postFireEnabled,
          "DefaultSuite.SniperFlickPrecisionTuned");

    Check(presets[kBuiltInPresetFlick2ndHead].behavior == BehaviorKind::Flick2nd &&
          presets[kBuiltInPresetFlick2ndHead].planner == TrajectoryPlannerKind::Bezier &&
          presets[kBuiltInPresetFlick2ndHead].flick2ndInnerPlanner == TrajectoryPlannerKind::ResponseCurve &&
          presets[kBuiltInPresetFlick2ndHead].renderer == OutputRendererKind::AbCurves1kHzGru &&
          presets[kBuiltInPresetFlick2ndHead].countModel == CountConversionKind::AngleThenPixels,
          "DefaultSuite.Flick2ndHeadTuned");

    Check(presets[kBuiltInPresetMagneticBurst].behavior == BehaviorKind::MagneticTrigger &&
          presets[kBuiltInPresetMagneticBurst].planner == TrajectoryPlannerKind::ResponseCurve &&
          presets[kBuiltInPresetMagneticBurst].renderer == OutputRendererKind::AbCurves1kHzGru &&
          presets[kBuiltInPresetMagneticBurst].tailMotion.postFireEnabled,
          "DefaultSuite.MagneticBurstTuned");

    Check(presets[kBuiltInPresetAssistStaticAbc].behavior == BehaviorKind::Tracking &&
          presets[kBuiltInPresetAssistStaticAbc].engagementGate == EngagementGateKind::InitiationTakeover &&
          presets[kBuiltInPresetAssistStaticAbc].planner == TrajectoryPlannerKind::AbCurvesNeural &&
          presets[kBuiltInPresetAssistStaticAbc].renderer == OutputRendererKind::AbCurves1kHzGru &&
          NearlyEqual(presets[kBuiltInPresetAssistStaticAbc].abCurvesStaticMicroThresholdDeg, 0.85f) &&
          presets[kBuiltInPresetAssistStaticAbc].switchingFeel.postKillSwitchWindowMs >= 220.0f,
          "DefaultSuite.AssistStaticAbcTuned");

    Check(presets[kBuiltInPresetSkillProjectile].behavior == BehaviorKind::Flick &&
          presets[kBuiltInPresetSkillProjectile].planner == TrajectoryPlannerKind::HybridPid &&
          presets[kBuiltInPresetSkillProjectile].renderer == OutputRendererKind::Direct300HzQ16 &&
          !presets[kBuiltInPresetSkillProjectile].tailMotion.postKillEnabled &&
          !presets[kBuiltInPresetSkillProjectile].tailMotion.postReleaseEnabled &&
          !presets[kBuiltInPresetSkillProjectile].tailMotion.postFireEnabled,
          "DefaultSuite.SkillProjectileSnapTuned");

    Check(presets[kBuiltInPresetSequenceCombo].behavior == BehaviorKind::Tracking &&
          presets[kBuiltInPresetSequenceCombo].planner == TrajectoryPlannerKind::ResponseCurve &&
          presets[kBuiltInPresetSequenceCombo].motionParams.responseCurveProportionalMode &&
          presets[kBuiltInPresetSequenceCombo].renderer == OutputRendererKind::Direct300HzQ16 &&
          presets[kBuiltInPresetSequenceCombo].useQ16Convergence &&
          presets[kBuiltInPresetSequenceCombo].bonePolicy.continuousAnchorEnabled &&
          !presets[kBuiltInPresetSequenceCombo].tailMotion.postFireEnabled,
          "DefaultSuite.SequenceComboTrackTuned");

    // Verify exact JSON round-trip equivalence across all 8 built-in presets (zero serialization/clamp drift).
    {
        const std::string encoded = OW::Config::BehaviorPresetJson::EncodeLibrary(presets, false);
        std::vector<BehaviorPreset> decoded;
        Check(OW::Config::BehaviorPresetJson::DecodeLibrary(encoded, decoded, nullptr, true),
              "DefaultSuite.JsonRoundTripDecodeSucceeded");
        Check(decoded.size() == presets.size(), "DefaultSuite.JsonRoundTripCountMatches");
        if (decoded.size() == presets.size()) {
            for (size_t i = 0; i < presets.size(); ++i) {
                Check(decoded[i] == presets[i], "DefaultSuite.JsonRoundTripExactMatch");
            }
        }
    }
}

void TestScopedZoomCompensationAndRuleSpeedSensitivity() {
    constexpr float kDegToRad = 3.14159265358979323846f / 180.0f;

    auto makePerspectiveViewProj = [&](float vFovDeg, float yawRad) {
        // Orthonormal camera view rotation around Y * DirectX row-vector perspective matrix:
        // m22 = cot(vFov/2), m34 = 1.0 -> |col2|/|col4| == cot(vFov/2) regardless of yaw.
        const float cotHalf = 1.0f / std::tan(0.5f * vFovDeg * kDegToRad);
        const float c = std::cos(yawRad);
        const float s = std::sin(yawRad);
        OW::Matrix m{};
        m.m11 = c * cotHalf;
        m.m12 = 0.0f;
        m.m14 = -s;
        m.m22 = cotHalf;
        m.m24 = 0.0f;
        m.m31 = s * cotHalf;
        m.m32 = 0.0f;
        m.m34 = c;
        return m;
    };

    // 1. Scoped-Zoom Sensitivity Compensation (unscoped Cassidy vs scoped Widowmaker/Ashe).
    {
        const OW::Matrix hipProj = makePerspectiveViewProj(70.53f, 0.42f);   // 103 deg 16:9 hipfire (~1.414)
        const OW::Matrix widowProj = makePerspectiveViewProj(30.2f, -0.73f); // Widowmaker scoped (~3.70)
        const OW::Matrix asheProj = makePerspectiveViewProj(40.0f, 1.15f);   // Ashe ADS (~2.75)

        Check(NearlyEqual(OW::ExtractMatrixCotHalfVerticalFov(hipProj), 1.414f, 0.02f),
              "ScopedZoom.ExtractCotHalfVFovHipfire");
        Check(NearlyEqual(OW::ExtractMatrixCotHalfVerticalFov(widowProj), 3.70f, 0.05f),
              "ScopedZoom.ExtractCotHalfVFovWidowScoped");
        Check(NearlyEqual(OW::ExtractMatrixCotHalfVerticalFov(asheProj), 2.75f, 0.05f),
              "ScopedZoom.ExtractCotHalfVFovAsheScoped");

        OW::Config::OutputConversionSnapshot snap{};
        snap.yawCountsPerRadian = 1000.0f;
        snap.pitchCountsPerRadian = 1000.0f;
        snap.baseYaw = 1000.0f;
        snap.autoScopedZoomCompensation = true;
        snap.scopedCountsMultiplier = 100.0f / 37.89f;

        const uint64_t cassidy = static_cast<uint64_t>(OW::eHero::HERO_MCCREE);
        const uint64_t widow = static_cast<uint64_t>(OW::eHero::HERO_WIDOWMAKER);
        const uint64_t ashe = static_cast<uint64_t>(OW::eHero::HERO_ASHE);

        float yawCpr = 0.0f, pitchCpr = 0.0f, mult = 0.0f;
        OW::ResolveEffectiveOutputCountsPerRadian(snap, cassidy, hipProj, yawCpr, pitchCpr, &mult);
        Check(NearlyEqual(mult, 1.0f, 1e-4f) && NearlyEqual(yawCpr, 1000.0f, 1e-2f),
              "ScopedZoom.CassidyUnscopedIs1x");

        // Non-scoped hero stays 1.0x even if projection matrix has narrow FOV.
        OW::ResolveEffectiveOutputCountsPerRadian(snap, cassidy, widowProj, yawCpr, pitchCpr, &mult);
        Check(NearlyEqual(mult, 1.0f, 1e-4f), "ScopedZoom.NonScopedHeroNeverCompensates");

        // Widowmaker hipfire stays 1.0x; scoped Widowmaker scales by 100 / 37.89 (~2.6392x)
        // so the physical angular turn rate matches unscoped Cassidy.
        OW::ResolveEffectiveOutputCountsPerRadian(snap, widow, hipProj, yawCpr, pitchCpr, &mult);
        Check(NearlyEqual(mult, 1.0f, 1e-4f), "ScopedZoom.WidowHipfireIs1x");

        OW::ResolveEffectiveOutputCountsPerRadian(snap, widow, widowProj, yawCpr, pitchCpr, &mult);
        const float expectedWidowMult = 100.0f / 37.89f;
        Check(NearlyEqual(mult, expectedWidowMult, 1e-3f) &&
              NearlyEqual(yawCpr, 1000.0f * expectedWidowMult, 0.5f) &&
              NearlyEqual(pitchCpr, 1000.0f * expectedWidowMult, 0.5f),
              "ScopedZoom.WidowScopedCompensatesConsistentTurnRate");

        // Ashe scoped ADS also compensates cleanly.
        snap.scopedCountsMultiplier = 100.0f / 51.47f;
        OW::ResolveEffectiveOutputCountsPerRadian(snap, ashe, asheProj, yawCpr, pitchCpr, &mult);
        Check(NearlyEqual(mult, 100.0f / 51.47f, 1e-3f), "ScopedZoom.AsheScopedCompensates");

        // Disabling autoScopedZoomCompensation returns strictly 1.0x.
        snap.autoScopedZoomCompensation = false;
        OW::ResolveEffectiveOutputCountsPerRadian(snap, widow, widowProj, yawCpr, pitchCpr, &mult);
        Check(NearlyEqual(mult, 1.0f, 1e-4f), "ScopedZoom.DisabledToggleReturns1x");

        // Config INI persistence round-trip for autoScopedZoomCompensation & scopedRelativeSensitivityPercent.
        std::error_code ec;
        const auto tempDir = std::filesystem::temp_directory_path(ec) / "remake_scoped_zoom_selftest";
        std::filesystem::remove_all(tempDir, ec);
        std::filesystem::create_directories(tempDir, ec);
        const std::string iniPath = (tempDir / "config.ini").string();

        OW::Config::ResetToDefaults();
        {
            OW::Config::ScopedConfigEdit edit;
            OW::Config::autoScopedZoomCompensation = false;
            OW::Config::scopedRelativeSensitivityPercent = 51.47f;
        }
        Check(OW::Config::SaveAllConfig(iniPath), "ScopedZoom.SaveConfigSucceeded");
        OW::Config::ResetToDefaults();
        Check(OW::Config::LoadConfig(iniPath) == OW::Config::ConfigLoadResult::Loaded,
              "ScopedZoom.LoadConfigSucceeded");
        {
            OW::Config::ScopedConfigRead readScope;
            Check(!OW::Config::autoScopedZoomCompensation &&
                  NearlyEqual(OW::Config::scopedRelativeSensitivityPercent, 51.47f, 1e-2f),
                  "ScopedZoom.IniRoundTripPreserved");
        }
        OW::Config::ResetToDefaults();
        std::filesystem::remove_all(tempDir, ec);
    }

    // 2. All 3 Rule Planners (0=HybridPid, 1=ResponseCurve, 2=Bezier) scale monotonically
    //    across speed 50% < 100% < 200%, and ResponseCurve is independent of hero dynamic FOV.
    {
        const OW::Vector3 local(0.0f, 0.0f, 0.0f);
        const OW::Vector3 target(0.05f, 0.14f, 0.0f); // ~8.5 deg
        constexpr float kDt = 1.0f / 144.0f;

        auto measureRuleDisplacement = [&](int method, float speedPct, float fovDeg, bool proportional) -> float {
            OW::ResetAimSmoothingState();
            OW::AimPlan::Motion m{};
            m.method = method;
            m.angularSpeedScale = 100.0f;
            m.bezierSpeed = 220.0f;
            m.responseCurveProportionalMode = proportional;
            m.responseCurve = OW::AimResponseCurve::Preset(1);
            OW::Vector3 cur = local;
            for (int tick = 0; tick < 3; ++tick) {
                OW::Config::selectedAimSample = static_cast<uint64_t>(method * 100000 + tick * 6944 + 1);
                cur = OW::SmoothDispatchRuleKernel(cur, target, speedPct / 100.0f, m, fovDeg, kDt);
            }
            return (cur - local).Size();
        };

        for (int method = 0; method < OW::Remake::kRulePlannerCount; ++method) {
            const float d50 = measureRuleDisplacement(method, 50.0f, 15.0f, false);
            const float d100 = measureRuleDisplacement(method, 100.0f, 15.0f, false);
            const float d200 = measureRuleDisplacement(method, 200.0f, 15.0f, false);
            Check(d50 > 1e-6f && d50 < d100 && d100 < d200,
                  "RulePlanner.MonotonicSpeed50_100_200");
        }

        // ResponseCurve (both curve and proportional modes) MUST be independent of dynamic FOV (5 deg vs 25 deg).
        const float rcFov5 = measureRuleDisplacement(1, 100.0f, 5.0f, false);
        const float rcFov25 = measureRuleDisplacement(1, 100.0f, 25.0f, false);
        Check(NearlyEqual(rcFov5, rcFov25, 1e-5f), "RulePlanner.ResponseCurveIndependentOfDynamicFov");

        const float rcPropFov5 = measureRuleDisplacement(1, 100.0f, 5.0f, true);
        const float rcPropFov25 = measureRuleDisplacement(1, 100.0f, 25.0f, true);
        Check(NearlyEqual(rcPropFov5, rcPropFov25, 1e-5f),
              "RulePlanner.ResponseCurveProportionalIndependentOfDynamicFov");
    }
}

void TestV1ToV2AutoBackupMigrationAndStartupDialog() {
    using namespace OW::Remake;
    namespace BPJ = OW::Config::BehaviorPresetJson;

    // 1. V1BackupPathFor naming convention (.json -> .v1.bak.json).
    {
        const std::string bak = BPJ::V1BackupPathFor("C:/cfg/behavior_presets.json");
        Check(bak.size() >= 28 &&
              bak.substr(bak.size() - 28) == "behavior_presets.v1.bak.json",
              "V1Migration.BackupPathUsesV1BakJsonSuffix");
    }

    // 2. Pure in-memory v1 -> v2 decode covers built-in upgrades + all custom v1 kernels (incl. id=8).
    const std::string v1SampleJson = R"({
  "schemaVersion": 1,
  "presets": [
    {
      "id": 1,
      "name": "Beam-Track-Adhesion",
      "builtIn": true,
      "behavior": 0,
      "kernel": 1,
      "motionParams": { "method": 1, "angularSpeedScale": 100.0 }
    },
    {
      "id": 2,
      "name": "Sniper-Flick-Precision",
      "builtIn": true,
      "behavior": 1,
      "kernel": 3,
      "motionParams": { "method": 3, "bezierSpeed": 58.0 }
    },
    {
      "id": 8,
      "name": "Hitscan-Track-noLegit",
      "builtIn": false,
      "behavior": 0,
      "firePolicy": 6,
      "speedScale": 100.0,
      "baseSpeed": 100.0,
      "flick2ndInnerKernel": 2,
      "kernel": 0,
      "countModel": 0,
      "useQ16Convergence": true,
      "motionParams": {
        "method": 0,
        "angularSpeedScale": 200.0,
        "hybridConstantSpeedDeg": 84.8723,
        "hybridMaxSpeedDeg": 763.8507,
        "hybridAccelerationDeg": 1850.0,
        "hybridDecelerationDeg": 2600.0
      },
      "abCurvesUseRenderer": true
    },
    {
      "id": 9,
      "name": "Custom-Shuwu-Legacy",
      "builtIn": false,
      "behavior": 0,
      "speedScale": 80.0,
      "baseSpeed": 125.0,
      "flick2ndInnerKernel": 1,
      "kernel": 1,
      "motionParams": { "method": 1, "angularSpeedScale": 100.0 },
      "abCurvesUseRenderer": true
    },
    {
      "id": 10,
      "name": "Custom-Bezier-V1",
      "builtIn": false,
      "behavior": 1,
      "flick2ndInnerKernel": 3,
      "kernel": 3,
      "motionParams": { "method": 3, "bezierSpeed": 58.0 },
      "abCurvesUseRenderer": true
    },
    {
      "id": 11,
      "name": "Custom-ABC-Continuous",
      "builtIn": false,
      "behavior": 0,
      "kernel": 4,
      "abCurvesUseRenderer": true,
      "motionParams": { "method": 2, "angularSpeedScale": 100.0 }
    },
    {
      "id": 12,
      "name": "Custom-ABC-Static-Direct",
      "builtIn": false,
      "behavior": 0,
      "kernel": 5,
      "abCurvesUseRenderer": false,
      "motionParams": { "method": 2, "angularSpeedScale": 100.0 }
    }
  ]
})";

    {
        std::vector<BehaviorPreset> decoded;
        int parsedVersion = 0;
        bool migratedFromV1 = false;
        Check(BPJ::DecodeLibrary(v1SampleJson, decoded, &parsedVersion, true, &migratedFromV1),
              "V1Migration.InMemoryDecodeSucceeds");
        Check(parsedVersion == 1 && migratedFromV1, "V1Migration.ReportsV1AndMigratedFlag");
        Check(decoded.size() == static_cast<size_t>(kBuiltInPresetCount + 5),
              "V1Migration.ContainsAll8BuiltInsPlus5Customs");

        auto findById = [&](int id) -> const BehaviorPreset* {
            const auto it = std::find_if(decoded.begin(), decoded.end(),
                                         [id](const BehaviorPreset& p) { return p.id == id; });
            return it == decoded.end() ? nullptr : &(*it);
        };

        // Built-ins upgraded to v2 factory definitions (retired Shuwu / old Bezier replaced).
        const auto* b1 = findById(kBuiltInPresetBeamTrack);
        const auto* b2 = findById(kBuiltInPresetSniperFlick);
        const auto* b7 = findById(kBuiltInPresetSequenceCombo);
        Check(b1 != nullptr && b1->builtIn && b1->planner == TrajectoryPlannerKind::HybridPid &&
              b1->renderer == OutputRendererKind::AbCurves1kHzGru,
              "V1Migration.BuiltIn1UpgradedFromShuwuToV2HybridGru");
        Check(b2 != nullptr && b2->builtIn && b2->planner == TrajectoryPlannerKind::Bezier &&
              b2->renderer == OutputRendererKind::AbCurves1kHzGru &&
              b2->motionParams.bezierSpeed >= 240.0f,
              "V1Migration.BuiltIn2UpgradedToV2BezierDegPerSecAndGru");
        Check(b7 != nullptr && b7->builtIn && b7->planner == TrajectoryPlannerKind::ResponseCurve &&
              b7->motionParams.responseCurveProportionalMode && NearlyEqual(b7->speedScale, 200.0f),
              "V1Migration.BuiltIn7UpgradedToV2SequenceProportional");

        // Custom id=8 ("Hitscan-Track-noLegit"): firePolicy=6, folded speedScale=200%, HybridPid + Direct300HzQ16.
        const auto* c8 = findById(8);
        Check(c8 != nullptr && !c8->builtIn && c8->name == "Hitscan-Track-noLegit" &&
              c8->firePolicy == 6 &&
              NearlyEqual(c8->speedScale, 200.0f) &&
              NearlyEqual(c8->motionParams.angularSpeedScale, 100.0f) &&
              NearlyEqual(c8->motionParams.hybridMaxSpeedDeg, 763.8507f, 1e-2f) &&
              c8->engagementGate == EngagementGateKind::Immediate &&
              c8->planner == TrajectoryPlannerKind::HybridPid &&
              c8->renderer == OutputRendererKind::Direct300HzQ16 &&
              c8->flick2ndInnerPlanner == TrajectoryPlannerKind::ResponseCurve,
              "V1Migration.CustomId8PreservedAndSpeedFolded");

        // Custom id=9 (retired Shuwu -> HybridPid, 80 * 1.25 = 100%, flick2ndInnerKernel 1 -> HybridPid).
        const auto* c9 = findById(9);
        Check(c9 != nullptr && !c9->builtIn &&
              NearlyEqual(c9->speedScale, 100.0f) &&
              c9->planner == TrajectoryPlannerKind::HybridPid &&
              c9->flick2ndInnerPlanner == TrajectoryPlannerKind::HybridPid,
              "V1Migration.CustomShuwuMigratedToHybridPid");

        // Custom id=10 (v1 Bezier 58 -> 232 deg/s, flick2ndInnerKernel 3 -> Bezier).
        const auto* c10 = findById(10);
        Check(c10 != nullptr && !c10->builtIn &&
              c10->planner == TrajectoryPlannerKind::Bezier &&
              NearlyEqual(c10->motionParams.bezierSpeed, 232.0f, 1e-2f) &&
              c10->flick2ndInnerPlanner == TrajectoryPlannerKind::Bezier,
              "V1Migration.CustomBezierSpeedScaledToDegPerSec");

        // Custom id=11 (v1 AbCurvesContinuous + renderer=true -> Immediate + Neural + 1kHz GRU, fallback method 2->1).
        const auto* c11 = findById(11);
        Check(c11 != nullptr &&
              c11->engagementGate == EngagementGateKind::Immediate &&
              c11->planner == TrajectoryPlannerKind::AbCurvesNeural &&
              c11->renderer == OutputRendererKind::AbCurves1kHzGru &&
              c11->motionParams.method == RulePlannerIndex(TrajectoryPlannerKind::ResponseCurve),
              "V1Migration.CustomAbcContinuousMigrated");

        // Custom id=12 (v1 AbCurvesStatic + renderer=false -> InitiationTakeover + Neural + Direct300HzQ16).
        const auto* c12 = findById(12);
        Check(c12 != nullptr &&
              c12->engagementGate == EngagementGateKind::InitiationTakeover &&
              c12->planner == TrajectoryPlannerKind::AbCurvesNeural &&
              c12->renderer == OutputRendererKind::Direct300HzQ16 &&
              c12->motionParams.method == RulePlannerIndex(TrajectoryPlannerKind::ResponseCurve),
              "V1Migration.CustomAbcStaticDirectMigrated");
    }

    // 3. Full on-disk LoadConfig auto-backup (.v1.bak.json) + atomic rewrite to v2 + idempotence.
    {
        std::error_code ec;
        const auto tempDir = std::filesystem::temp_directory_path(ec) / "remake_v1_migration_selftest";
        std::filesystem::remove_all(tempDir, ec);
        std::filesystem::create_directories(tempDir, ec);

        const std::string iniPath = (tempDir / "config.ini").string();
        const std::string presetPath = OW::Config::BehaviorPresetsPath(iniPath);
        const std::string backupPath = BPJ::V1BackupPathFor(presetPath);

        // Seed valid config.ini and config.heroes.json referencing custom id=8, then overwrite behavior_presets.json with v1.
        OW::Config::ResetToDefaults();
        Check(OW::Config::SaveAllConfig(iniPath), "V1Migration.Disk.SeedBaselineSaved");
        {
            std::ofstream out(presetPath, std::ios::binary | std::ios::trunc);
            out << v1SampleJson;
        }
        Check(!std::filesystem::exists(backupPath), "V1Migration.Disk.NoBackupBeforeLoad");

        OW::Config::ResetToDefaults();
        Check(OW::Config::LoadConfig(iniPath) == OW::Config::ConfigLoadResult::Loaded,
              "V1Migration.Disk.LoadConfigMigratesSuccessfully");

        // Verify .v1.bak.json exists and matches original v1 bytes verbatim.
        Check(std::filesystem::exists(backupPath), "V1Migration.Disk.V1BackupCreated");
        {
            std::ifstream inBak(backupPath, std::ios::binary);
            std::ostringstream ssBak;
            ssBak << inBak.rdbuf();
            Check(ssBak.str() == v1SampleJson, "V1Migration.Disk.V1BackupBytesExact");
        }

        // Verify behavior_presets.json on disk is now schemaVersion == 2 and contains custom id=8.
        {
            std::ifstream inCur(presetPath, std::ios::binary);
            std::ostringstream ssCur;
            ssCur << inCur.rdbuf();
            std::vector<BehaviorPreset> diskDecoded;
            int diskVersion = 0;
            bool diskMigrated = true;
            Check(BPJ::DecodeLibrary(ssCur.str(), diskDecoded, &diskVersion, true, &diskMigrated) &&
                  diskVersion == kRemakeSchemaVersion && !diskMigrated,
                  "V1Migration.Disk.RewrittenToSchemaV2");
        }
        {
            OW::Config::ScopedConfigRead readScope;
            const auto* loaded8 = OW::Config::FindBehaviorPreset(8);
            Check(loaded8 != nullptr &&
                  loaded8->name == "Hitscan-Track-noLegit" &&
                  loaded8->firePolicy == 6 &&
                  NearlyEqual(loaded8->speedScale, 200.0f),
                  "V1Migration.Disk.InMemoryCustomId8Active");
        }

        // Second LoadLibraryFromFileDetailed must load directly as v2 (no re-migration).
        {
            std::vector<BehaviorPreset> reloaded;
            std::string bakOut;
            const auto status2 = BPJ::LoadLibraryFromFileDetailed(presetPath, reloaded, true, &bakOut);
            Check(status2 == BPJ::LoadLibraryStatus::Loaded && bakOut.empty(),
                  "V1Migration.Disk.SecondLoadIsDirectV2");
        }

        // Pre-existing .v1.bak.json MUST NEVER be overwritten on any subsequent v1 load.
        {
            const std::string secondV1Json =
                R"({"schemaVersion":1,"presets":[{"id":15,"name":"Later-V1-Custom","builtIn":false,"kernel":0}]})";
            {
                std::ofstream out(presetPath, std::ios::binary | std::ios::trunc);
                out << secondV1Json;
            }
            std::vector<BehaviorPreset> reloaded;
            std::string bakOut;
            const auto status3 = BPJ::LoadLibraryFromFileDetailed(presetPath, reloaded, true, &bakOut);
            Check(status3 == BPJ::LoadLibraryStatus::MigratedFromV1 && bakOut == backupPath,
                  "V1Migration.Disk.SecondV1LoadStillMigrates");
            std::ifstream inBak(backupPath, std::ios::binary);
            std::ostringstream ssBak;
            ssBak << inBak.rdbuf();
            Check(ssBak.str() == v1SampleJson,
                  "V1Migration.Disk.PreExistingV1BackupNeverOverwritten");
        }

        // Corrupt v1 JSON MUST fail load, create NO backup, and preserve original corrupt file.
        {
            const auto corruptDir = tempDir / "corrupt_v1";
            std::filesystem::create_directories(corruptDir, ec);
            const std::string corruptPresets = (corruptDir / "behavior_presets.json").string();
            const std::string corruptBak = BPJ::V1BackupPathFor(corruptPresets);
            const std::string brokenV1 = R"({"schemaVersion":1,"presets":[BROKEN)";
            {
                std::ofstream out(corruptPresets, std::ios::binary | std::ios::trunc);
                out << brokenV1;
            }
            std::vector<BehaviorPreset> outPresets;
            const auto badStatus = BPJ::LoadLibraryFromFileDetailed(corruptPresets, outPresets, true);
            Check(badStatus == BPJ::LoadLibraryStatus::Invalid && !std::filesystem::exists(corruptBak),
                  "V1Migration.Disk.CorruptV1FailsWithoutCreatingBackup");
        }

        OW::Config::ResetToDefaults();
        std::filesystem::remove_all(tempDir, ec);
    }

    // 4. Verify main.cpp shows MessageBoxW on interactive LoadConfig failure after flushing diagnostics.
    {
        const auto mainCppPath = std::filesystem::path(__FILE__).parent_path().parent_path() / "src" / "main.cpp";
        std::ifstream in(mainCppPath, std::ios::binary);
        std::ostringstream ss;
        ss << in.rdbuf();
        const std::string src = ss.str();
        const size_t loadFailPos = src.find("OW::Config::LoadConfig(configPath) != OW::Config::ConfigLoadResult::Loaded");
        const size_t msgBoxPos = src.find("MessageBoxW(");
        const size_t dialogCallPos = (loadFailPos != std::string::npos)
            ? src.find("ShowConfigLoadFailureDialog(", loadFailPos)
            : std::string::npos;
        const size_t flushPos = (loadFailPos != std::string::npos)
            ? src.find("shutdownEarlyDiagnosticsAndTrace();", loadFailPos)
            : std::string::npos;
        Check(loadFailPos != std::string::npos &&
              msgBoxPos != std::string::npos &&
              src.find("MB_ICONERROR", msgBoxPos) != std::string::npos &&
              flushPos != std::string::npos &&
              dialogCallPos != std::string::npos &&
              flushPos < dialogCallPos &&
              src.find("!V2::Launcher::enabled", loadFailPos) < dialogCallPos,
              "MainStartup.ConfigLoadFailureShowsMessageBoxWAfterFlush");
    }
}

} // namespace

int main() {
    TestStrongReferencesAndDeleteProtection();
    TestMotionKernelMutualExclusionAndRuleKernels();
    TestCountModelsAndQ16Convergence();
    TestCleanBreakSchemaAndPersistence();
    TestDefaultBehaviorPresetSuite();
    TestScopedZoomCompensationAndRuleSpeedSensitivity();
    TestV1ToV2AutoBackupMigrationAndStartupDialog();

    std::printf("[RemakePresetSchemaSelfTest] checks=%d failures=%d\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
