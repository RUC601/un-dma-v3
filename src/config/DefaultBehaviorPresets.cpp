#include "Game/BehaviorPreset.hpp"

#include <utility>
#include <vector>

namespace OW::Remake {

namespace {

BehaviorPreset MakePresetHitscanTrackLegit() {
    BehaviorPreset p{};
    p.id = kBuiltInPresetHitscanTrack;
    p.name = "Hitscan-Track-Legit";
    p.builtIn = true;
    p.behavior = BehaviorKind::Tracking;
    p.firePolicy = static_cast<int>(OW::FirePolicyType::TrackingWithHold);
    p.speedScale = 100.0f;
    p.pitchScale = 1.0f;
    p.maxAimTimeMs = 0.0f;
    p.stopAssistInsideHitbox = true;
    p.trackingDeadzone = 0.0f;

    p.engagementGate = EngagementGateKind::Immediate;
    p.planner = TrajectoryPlannerKind::HybridPid;
    p.renderer = OutputRendererKind::AbCurves1kHzGru;
    p.countModel = CountConversionKind::UnAngle;
    p.useQ16Convergence = true;
    p.motionParams.method = RulePlannerIndex(TrajectoryPlannerKind::HybridPid);
    p.motionParams.angularSpeedScale = 100.0f;
    p.motionParams.pidP = 0.72f;
    p.motionParams.pidI = 0.015f;
    p.motionParams.pidD = 0.03f;
    p.motionParams.pidMaxIntegral = 10.0f;
    p.motionParams.hybridConstantSpeedDeg = 55.0f;
    p.motionParams.hybridMaxSpeedDeg = 540.0f;
    p.motionParams.hybridAccelerationDeg = 1850.0f;
    p.motionParams.hybridDecelerationDeg = 2600.0f;
    p.motionParams.hybridNearRadiusDeg = 1.8f;
    p.motionParams.hybridTargetMotionGain = 0.72f;
    p.motionParams.hybridSuddenMotionBoost = 1.25f;
    p.motionParams.hybridDeadzoneDeg = 0.04f;

    p.bonePolicy.continuousAnchorEnabled = true;
    p.bonePolicy.lowerBodyPassiveCatch = true;
    p.bonePolicy.safeEnvelopeRadiusScale = 0.76f;
    p.bonePolicy.xRecenterTauMs = 450.0f;
    p.bonePolicy.yRecenterTauMs = 900.0f;
    p.bonePolicy.handDwellFreezeMs = 320.0f;
    p.bonePolicy.boneTransitionMs = 80.0f;
    p.bonePolicy.excludeLimbsByDefault = false;
    p.bonePolicy.allowLimbsOnLeakShot = true;
    p.bonePolicy.allowLimbsOnExecuteHp = true;

    p.switchingFeel.rampInManualMs = 60.0f;
    p.switchingFeel.rampInAutoMs = 175.0f;
    p.switchingFeel.crossoverRejectionEnabled = true;
    p.switchingFeel.crossoverMinDwellMs = 90.0f;
    p.switchingFeel.postKillSwitchWindowMs = 180.0f;

    p.tailMotion.postKillEnabled = true;
    p.tailMotion.postKillLagMinMs = 90.0f;
    p.tailMotion.postKillLagMaxMs = 150.0f;
    p.tailMotion.postKillDecayTauMs = 55.0f;
    p.tailMotion.postReleaseEnabled = true;
    p.tailMotion.postReleaseAlpha = 0.50f;
    p.tailMotion.postReleaseDurationMs = 42.0f;
    p.tailMotion.postReleaseMaxDeg = 0.55f;
    p.tailMotion.postFireEnabled = false;

    p.tactical.embreePeekHold = true;
    p.tactical.shoulderPeekMaxExposure = 0.35f;
    p.tactical.shoulderPeekMaxMs = 110.0f;
    p.tactical.dynamicParkMarginM = 0.30f;
    p.tactical.airborneMixedPolicy = true;
    p.tactical.airborneHoldProb = 0.75f;
    p.tactical.randomizedReaction = true;
    p.tactical.reactionStdMeanMs = 145.0f;
    p.tactical.reactionStdSigmaMs = 28.0f;
    p.tactical.reactionHiMobMeanMs = 195.0f;
    p.tactical.reactionHiMobSigmaMs = 35.0f;
    p.tactical.reactionPreparedMeanMs = 65.0f;
    p.tactical.targetMicroOffset = true;

    NormalizeBehaviorPreset(p);
    return p;
}

BehaviorPreset MakePresetBeamTrackAdhesion() {
    BehaviorPreset p{};
    p.id = kBuiltInPresetBeamTrack;
    p.name = "Beam-Track-Adhesion";
    p.builtIn = true;
    p.behavior = BehaviorKind::Tracking;
    p.firePolicy = static_cast<int>(OW::FirePolicyType::TrackingWithHold);
    p.speedScale = 100.0f;
    p.pitchScale = 1.0f;
    p.stopAssistInsideHitbox = true;

    p.engagementGate = EngagementGateKind::Immediate;
    p.planner = TrajectoryPlannerKind::HybridPid;
    p.renderer = OutputRendererKind::AbCurves1kHzGru;
    p.countModel = CountConversionKind::UnAngle;
    p.useQ16Convergence = true;
    p.motionParams.method = RulePlannerIndex(TrajectoryPlannerKind::HybridPid);
    p.motionParams.angularSpeedScale = 100.0f;
    p.motionParams.pidP = 0.62f;
    p.motionParams.pidI = 0.02f;
    p.motionParams.pidD = 0.025f;
    p.motionParams.pidMaxIntegral = 12.0f;
    p.motionParams.hybridConstantSpeedDeg = 42.0f;
    p.motionParams.hybridMaxSpeedDeg = 480.0f;
    p.motionParams.hybridAccelerationDeg = 1600.0f;
    p.motionParams.hybridDecelerationDeg = 2200.0f;
    p.motionParams.hybridNearRadiusDeg = 2.2f;
    p.motionParams.hybridTargetMotionGain = 0.80f;
    p.motionParams.hybridSuddenMotionBoost = 1.15f;
    p.motionParams.hybridDeadzoneDeg = 0.03f;

    p.bonePolicy.continuousAnchorEnabled = true;
    p.bonePolicy.lowerBodyPassiveCatch = true;
    p.bonePolicy.safeEnvelopeRadiusScale = 0.78f;
    p.bonePolicy.xRecenterTauMs = 600.0f;
    p.bonePolicy.yRecenterTauMs = 30000.0f; // Near-zero vertical recentering for beam weapons
    p.bonePolicy.handDwellFreezeMs = 420.0f;
    p.bonePolicy.boneTransitionMs = 85.0f;
    p.bonePolicy.excludeLimbsByDefault = false;
    p.bonePolicy.allowLimbsOnLeakShot = true;
    p.bonePolicy.allowLimbsOnExecuteHp = true;

    p.switchingFeel.rampInManualMs = 70.0f;
    p.switchingFeel.rampInAutoMs = 190.0f;
    p.switchingFeel.crossoverRejectionEnabled = true;
    p.switchingFeel.crossoverMinDwellMs = 100.0f;
    p.switchingFeel.postKillSwitchWindowMs = 190.0f;

    p.tailMotion.postKillEnabled = true;
    p.tailMotion.postKillLagMinMs = 95.0f;
    p.tailMotion.postKillLagMaxMs = 155.0f;
    p.tailMotion.postKillDecayTauMs = 60.0f;
    p.tailMotion.postReleaseEnabled = true;
    p.tailMotion.postReleaseAlpha = 0.48f;
    p.tailMotion.postReleaseDurationMs = 45.0f;
    p.tailMotion.postReleaseMaxDeg = 0.50f;
    p.tailMotion.postFireEnabled = false;

    p.tactical.embreePeekHold = true;
    p.tactical.shoulderPeekMaxExposure = 0.32f;
    p.tactical.shoulderPeekMaxMs = 100.0f;
    p.tactical.dynamicParkMarginM = 0.25f;
    p.tactical.airborneMixedPolicy = false; // Beam tracks continuously through arcs
    p.tactical.randomizedReaction = true;
    p.tactical.reactionStdMeanMs = 140.0f;
    p.tactical.reactionStdSigmaMs = 26.0f;
    p.tactical.reactionHiMobMeanMs = 190.0f;
    p.tactical.reactionHiMobSigmaMs = 32.0f;
    p.tactical.reactionPreparedMeanMs = 60.0f;
    p.tactical.targetMicroOffset = true;

    NormalizeBehaviorPreset(p);
    return p;
}

BehaviorPreset MakePresetSniperFlickPrecision() {
    BehaviorPreset p{};
    p.id = kBuiltInPresetSniperFlick;
    p.name = "Sniper-Flick-Precision";
    p.builtIn = true;
    p.behavior = BehaviorKind::Flick;
    p.firePolicy = static_cast<int>(OW::FirePolicyType::SingleShot);
    p.speedScale = 100.0f;
    p.pitchScale = 1.0f;
    p.stopAssistInsideHitbox = true;

    p.engagementGate = EngagementGateKind::Immediate;
    p.planner = TrajectoryPlannerKind::Bezier;
    p.renderer = OutputRendererKind::AbCurves1kHzGru;
    p.countModel = CountConversionKind::UnAngle;
    p.useQ16Convergence = true;
    p.motionParams.method = RulePlannerIndex(TrajectoryPlannerKind::Bezier);
    p.motionParams.angularSpeedScale = 100.0f;
    p.motionParams.bezierControlPoints = 2;
    p.motionParams.bezierCurvature = 0.45f;
    p.motionParams.bezierSpeed = 260.0f; // deg/s angular speed

    p.bonePolicy.continuousAnchorEnabled = false;
    p.bonePolicy.lowerBodyPassiveCatch = false;
    p.bonePolicy.excludeLimbsByDefault = true;
    p.bonePolicy.allowLimbsOnLeakShot = true;
    p.bonePolicy.allowLimbsOnExecuteHp = true;

    p.switchingFeel.rampInManualMs = 45.0f;
    p.switchingFeel.rampInAutoMs = 150.0f;
    p.switchingFeel.crossoverRejectionEnabled = true;
    p.switchingFeel.crossoverMinDwellMs = 85.0f;
    p.switchingFeel.postKillSwitchWindowMs = 200.0f;

    p.tailMotion.postKillEnabled = true;
    p.tailMotion.postKillLagMinMs = 90.0f;
    p.tailMotion.postKillLagMaxMs = 145.0f;
    p.tailMotion.postKillDecayTauMs = 50.0f;
    p.tailMotion.postReleaseEnabled = false;
    p.tailMotion.postFireEnabled = true;
    p.tailMotion.postFireSubmitFenceMs = 5.0f;
    p.tailMotion.postFireAlpha = 0.32f;
    p.tailMotion.postFireDurationMs = 34.0f;
    p.tailMotion.postFirePitchRecoilScale = 0.35f;
    p.tailMotion.postFireMaxDeg = 0.45f;

    p.tactical.embreePeekHold = true;
    p.tactical.shoulderPeekMaxExposure = 0.35f;
    p.tactical.shoulderPeekMaxMs = 110.0f;
    p.tactical.dynamicParkMarginM = 0.30f;
    p.tactical.airborneMixedPolicy = true;
    p.tactical.airborneHoldProb = 0.80f;
    p.tactical.randomizedReaction = true;
    p.tactical.reactionStdMeanMs = 150.0f;
    p.tactical.reactionStdSigmaMs = 28.0f;
    p.tactical.reactionHiMobMeanMs = 200.0f;
    p.tactical.reactionHiMobSigmaMs = 36.0f;
    p.tactical.reactionPreparedMeanMs = 60.0f;
    p.tactical.targetMicroOffset = true;

    NormalizeBehaviorPreset(p);
    return p;
}

BehaviorPreset MakePresetFlick2ndHead() {
    BehaviorPreset p{};
    p.id = kBuiltInPresetFlick2ndHead;
    p.name = "Flick2nd-Head";
    p.builtIn = true;
    p.behavior = BehaviorKind::Flick2nd;
    p.firePolicy = static_cast<int>(OW::FirePolicyType::SingleShot);
    p.speedScale = 100.0f;
    p.pitchScale = 1.0f;
    p.stopAssistInsideHitbox = true;

    p.flick2ndTriggerGate = true;
    p.flick2ndBoxPadding = 8.0f;
    p.flick2ndInnerRadius = 34.0f;
    p.flick2ndInnerSmoothScale = 0.55f;
    p.flick2ndInnerPlanner = TrajectoryPlannerKind::ResponseCurve;

    p.engagementGate = EngagementGateKind::Immediate;
    p.planner = TrajectoryPlannerKind::Bezier;
    p.renderer = OutputRendererKind::AbCurves1kHzGru;
    p.countModel = CountConversionKind::AngleThenPixels;
    p.angleThenPixelsWindowDeg = 2.5f;
    p.useQ16Convergence = true;
    p.motionParams.method = RulePlannerIndex(TrajectoryPlannerKind::Bezier);
    p.motionParams.angularSpeedScale = 100.0f;
    p.motionParams.bezierControlPoints = 2;
    p.motionParams.bezierCurvature = 0.38f;
    p.motionParams.bezierSpeed = 240.0f; // deg/s angular speed
    p.motionParams.responseCurve = AimResponseCurve::Preset(1);

    p.bonePolicy.continuousAnchorEnabled = false;
    p.bonePolicy.lowerBodyPassiveCatch = false;
    p.bonePolicy.excludeLimbsByDefault = true;
    p.bonePolicy.allowLimbsOnLeakShot = true;
    p.bonePolicy.allowLimbsOnExecuteHp = true;

    p.switchingFeel.rampInManualMs = 50.0f;
    p.switchingFeel.rampInAutoMs = 155.0f;
    p.switchingFeel.crossoverRejectionEnabled = true;
    p.switchingFeel.crossoverMinDwellMs = 85.0f;
    p.switchingFeel.postKillSwitchWindowMs = 190.0f;

    p.tailMotion.postKillEnabled = true;
    p.tailMotion.postKillLagMinMs = 90.0f;
    p.tailMotion.postKillLagMaxMs = 145.0f;
    p.tailMotion.postKillDecayTauMs = 50.0f;
    p.tailMotion.postReleaseEnabled = false;
    p.tailMotion.postFireEnabled = true;
    p.tailMotion.postFireSubmitFenceMs = 5.0f;
    p.tailMotion.postFireAlpha = 0.30f;
    p.tailMotion.postFireDurationMs = 30.0f;
    p.tailMotion.postFirePitchRecoilScale = 0.35f;
    p.tailMotion.postFireMaxDeg = 0.42f;

    p.tactical.embreePeekHold = true;
    p.tactical.airborneMixedPolicy = true;
    p.tactical.airborneHoldProb = 0.80f;
    p.tactical.randomizedReaction = true;
    p.tactical.targetMicroOffset = true;

    NormalizeBehaviorPreset(p);
    return p;
}

BehaviorPreset MakePresetMagneticBurst() {
    BehaviorPreset p{};
    p.id = kBuiltInPresetMagneticBurst;
    p.name = "Magnetic-Burst";
    p.builtIn = true;
    p.behavior = BehaviorKind::MagneticTrigger;
    p.firePolicy = static_cast<int>(OW::FirePolicyType::SingleShot);
    p.speedScale = 100.0f;
    p.pitchScale = 1.0f;
    p.stopAssistInsideHitbox = true;

    p.magneticShotIntervalMs = 0.0f;
    p.magneticPostFirePauseMs = 35.0f;
    p.magneticRecoveryMs = 90.0f;
    p.magneticPostFireYawScale = 0.35f;
    p.magneticPostFirePitchScale = 0.0f;
    p.magneticPreFireBoostWindowMs = 45.0f;
    p.magneticPreFireBoostScale = 1.35f;

    p.engagementGate = EngagementGateKind::Immediate;
    p.planner = TrajectoryPlannerKind::ResponseCurve;
    p.renderer = OutputRendererKind::AbCurves1kHzGru;
    p.countModel = CountConversionKind::UnAngle;
    p.useQ16Convergence = true;
    p.motionParams.method = RulePlannerIndex(TrajectoryPlannerKind::ResponseCurve);
    p.motionParams.angularSpeedScale = 100.0f;
    p.motionParams.responseCurve = AimResponseCurve::Preset(1);

    p.bonePolicy.continuousAnchorEnabled = false;
    p.bonePolicy.lowerBodyPassiveCatch = false;
    p.bonePolicy.excludeLimbsByDefault = true;
    p.bonePolicy.allowLimbsOnLeakShot = true;
    p.bonePolicy.allowLimbsOnExecuteHp = true;

    p.switchingFeel.rampInManualMs = 50.0f;
    p.switchingFeel.rampInAutoMs = 155.0f;
    p.switchingFeel.crossoverRejectionEnabled = true;
    p.switchingFeel.crossoverMinDwellMs = 80.0f;
    p.switchingFeel.postKillSwitchWindowMs = 180.0f;

    p.tailMotion.postKillEnabled = true;
    p.tailMotion.postKillLagMinMs = 85.0f;
    p.tailMotion.postKillLagMaxMs = 140.0f;
    p.tailMotion.postKillDecayTauMs = 50.0f;
    p.tailMotion.postReleaseEnabled = false;
    p.tailMotion.postFireEnabled = true;
    p.tailMotion.postFireSubmitFenceMs = 5.0f;
    p.tailMotion.postFireAlpha = 0.25f;
    p.tailMotion.postFireDurationMs = 28.0f;
    p.tailMotion.postFirePitchRecoilScale = 0.30f;
    p.tailMotion.postFireMaxDeg = 0.38f;

    p.tactical.embreePeekHold = true;
    p.tactical.airborneMixedPolicy = true;
    p.tactical.airborneHoldProb = 0.75f;
    p.tactical.randomizedReaction = true;
    p.tactical.targetMicroOffset = true;

    NormalizeBehaviorPreset(p);
    return p;
}

BehaviorPreset MakePresetAssistStaticAbc() {
    BehaviorPreset p{};
    p.id = kBuiltInPresetAssistStaticAbc;
    p.name = "Assist-Static-ABC";
    p.builtIn = true;
    p.behavior = BehaviorKind::Tracking;
    p.firePolicy = static_cast<int>(OW::FirePolicyType::ManualOnly);
    p.speedScale = 100.0f;
    p.pitchScale = 1.0f;
    p.stopAssistInsideHitbox = true;

    p.engagementGate = EngagementGateKind::InitiationTakeover;
    p.planner = TrajectoryPlannerKind::AbCurvesNeural;
    p.renderer = OutputRendererKind::AbCurves1kHzGru;
    p.countModel = CountConversionKind::UnAngle;
    p.useQ16Convergence = true;
    p.motionParams.method = RulePlannerIndex(TrajectoryPlannerKind::HybridPid); // Fallback only when abcurves.dll missing
    p.abCurvesCommitMs = 16u;
    p.abCurvesStaticMinSpeedDegPerSec = 18.0f;
    p.abCurvesStaticAlignThreshold = 0.65f;
    p.abCurvesStaticTakeoverFovDeg = 12.0f;
    p.abCurvesStaticMicroHandsOff = true;
    p.abCurvesStaticMicroThresholdDeg = 0.85f;

    p.bonePolicy.continuousAnchorEnabled = true;
    p.bonePolicy.lowerBodyPassiveCatch = true;
    p.bonePolicy.safeEnvelopeRadiusScale = 0.75f;
    p.bonePolicy.xRecenterTauMs = 550.0f;
    p.bonePolicy.yRecenterTauMs = 1100.0f;
    p.bonePolicy.handDwellFreezeMs = 380.0f;
    p.bonePolicy.boneTransitionMs = 85.0f;
    p.bonePolicy.excludeLimbsByDefault = false;

    p.switchingFeel.rampInManualMs = 75.0f;
    p.switchingFeel.rampInAutoMs = 220.0f;
    p.switchingFeel.crossoverRejectionEnabled = true;
    p.switchingFeel.crossoverMinDwellMs = 110.0f;
    p.switchingFeel.postKillSwitchWindowMs = 260.0f;

    p.tailMotion.postKillEnabled = true;
    p.tailMotion.postKillLagMinMs = 100.0f;
    p.tailMotion.postKillLagMaxMs = 160.0f;
    p.tailMotion.postKillDecayTauMs = 60.0f;
    p.tailMotion.postReleaseEnabled = true;
    p.tailMotion.postReleaseAlpha = 0.45f;
    p.tailMotion.postReleaseDurationMs = 40.0f;
    p.tailMotion.postReleaseMaxDeg = 0.50f;
    p.tailMotion.postFireEnabled = false;

    p.tactical.embreePeekHold = true;
    p.tactical.airborneMixedPolicy = true;
    p.tactical.airborneHoldProb = 0.85f;
    p.tactical.randomizedReaction = true;
    p.tactical.targetMicroOffset = true;

    NormalizeBehaviorPreset(p);
    return p;
}

BehaviorPreset MakePresetSkillProjectileSnap() {
    BehaviorPreset p{};
    p.id = kBuiltInPresetSkillProjectile;
    p.name = "Skill-Projectile-Snap";
    p.builtIn = true;
    p.behavior = BehaviorKind::Flick;
    p.firePolicy = static_cast<int>(OW::FirePolicyType::ManualOnly);
    p.speedScale = 120.0f;
    p.pitchScale = 1.0f;
    p.stopAssistInsideHitbox = false;

    p.engagementGate = EngagementGateKind::Immediate;
    p.planner = TrajectoryPlannerKind::HybridPid;
    p.renderer = OutputRendererKind::Direct300HzQ16;
    p.countModel = CountConversionKind::UnAngle;
    p.useQ16Convergence = true;
    p.motionParams.method = RulePlannerIndex(TrajectoryPlannerKind::HybridPid);
    p.motionParams.angularSpeedScale = 100.0f;
    p.motionParams.pidP = 1.20f;
    p.motionParams.pidI = 0.02f;
    p.motionParams.pidD = 0.03f;
    p.motionParams.hybridConstantSpeedDeg = 120.0f;
    p.motionParams.hybridMaxSpeedDeg = 1080.0f;
    p.motionParams.hybridAccelerationDeg = 3200.0f;
    p.motionParams.hybridDecelerationDeg = 4200.0f;
    p.motionParams.hybridNearRadiusDeg = 1.5f;
    p.motionParams.hybridTargetMotionGain = 0.85f;
    p.motionParams.hybridDeadzoneDeg = 0.03f;

    p.bonePolicy.continuousAnchorEnabled = false;
    p.bonePolicy.lowerBodyPassiveCatch = false;
    p.bonePolicy.excludeLimbsByDefault = true;
    p.bonePolicy.allowLimbsOnLeakShot = true;
    p.bonePolicy.allowLimbsOnExecuteHp = true;

    p.switchingFeel.rampInManualMs = 20.0f;
    p.switchingFeel.rampInAutoMs = 40.0f;
    p.switchingFeel.crossoverRejectionEnabled = false;
    p.switchingFeel.postKillSwitchWindowMs = 80.0f;

    p.tailMotion.postKillEnabled = false;
    p.tailMotion.postReleaseEnabled = false;
    p.tailMotion.postFireEnabled = false;

    p.tactical.embreePeekHold = false;
    p.tactical.airborneMixedPolicy = false;
    p.tactical.randomizedReaction = false;
    p.tactical.targetMicroOffset = false;

    NormalizeBehaviorPreset(p);
    return p;
}

BehaviorPreset MakePresetSequenceComboTrack() {
    BehaviorPreset p{};
    p.id = kBuiltInPresetSequenceCombo;
    p.name = "Sequence-Combo-Track";
    p.builtIn = true;
    p.behavior = BehaviorKind::Tracking;
    p.firePolicy = static_cast<int>(OW::FirePolicyType::ManualOnly);
    p.speedScale = 200.0f;
    p.pitchScale = 1.0f;
    p.stopAssistInsideHitbox = true;

    p.engagementGate = EngagementGateKind::Immediate;
    p.planner = TrajectoryPlannerKind::ResponseCurve;
    p.renderer = OutputRendererKind::Direct300HzQ16;
    p.countModel = CountConversionKind::UnAngle;
    p.useQ16Convergence = true;
    p.motionParams.method = RulePlannerIndex(TrajectoryPlannerKind::ResponseCurve);
    p.motionParams.angularSpeedScale = 100.0f;
    p.motionParams.responseCurve = AimResponseCurve::Preset(1);
    p.motionParams.responseCurveProportionalMode = true;

    p.bonePolicy.continuousAnchorEnabled = true;
    p.bonePolicy.lowerBodyPassiveCatch = true;
    p.bonePolicy.safeEnvelopeRadiusScale = 0.76f;
    p.bonePolicy.xRecenterTauMs = 400.0f;
    p.bonePolicy.yRecenterTauMs = 800.0f;
    p.bonePolicy.handDwellFreezeMs = 260.0f;
    p.bonePolicy.boneTransitionMs = 70.0f;

    p.switchingFeel.rampInManualMs = 35.0f;
    p.switchingFeel.rampInAutoMs = 90.0f;
    p.switchingFeel.crossoverRejectionEnabled = true;
    p.switchingFeel.crossoverMinDwellMs = 75.0f;
    p.switchingFeel.postKillSwitchWindowMs = 120.0f;

    p.tailMotion.postKillEnabled = false;
    p.tailMotion.postReleaseEnabled = false;
    p.tailMotion.postFireEnabled = false;

    p.tactical.embreePeekHold = false;
    p.tactical.airborneMixedPolicy = false;
    p.tactical.randomizedReaction = false;
    p.tactical.targetMicroOffset = false;

    NormalizeBehaviorPreset(p);
    return p;
}

} // namespace

std::vector<BehaviorPreset> MakeBuiltInBehaviorPresets() {
    std::vector<BehaviorPreset> presets;
    presets.reserve(kBuiltInPresetCount);
    presets.push_back(MakePresetHitscanTrackLegit());
    presets.push_back(MakePresetBeamTrackAdhesion());
    presets.push_back(MakePresetSniperFlickPrecision());
    presets.push_back(MakePresetFlick2ndHead());
    presets.push_back(MakePresetMagneticBurst());
    presets.push_back(MakePresetAssistStaticAbc());
    presets.push_back(MakePresetSkillProjectileSnap());
    presets.push_back(MakePresetSequenceComboTrack());
    return presets;
}

bool MakeBuiltInBehaviorPresetById(int presetId, BehaviorPreset& outPreset) {
    switch (presetId) {
    case kBuiltInPresetHitscanTrack:
        outPreset = MakePresetHitscanTrackLegit();
        return true;
    case kBuiltInPresetBeamTrack:
        outPreset = MakePresetBeamTrackAdhesion();
        return true;
    case kBuiltInPresetSniperFlick:
        outPreset = MakePresetSniperFlickPrecision();
        return true;
    case kBuiltInPresetFlick2ndHead:
        outPreset = MakePresetFlick2ndHead();
        return true;
    case kBuiltInPresetMagneticBurst:
        outPreset = MakePresetMagneticBurst();
        return true;
    case kBuiltInPresetAssistStaticAbc:
        outPreset = MakePresetAssistStaticAbc();
        return true;
    case kBuiltInPresetSkillProjectile:
        outPreset = MakePresetSkillProjectileSnap();
        return true;
    case kBuiltInPresetSequenceCombo:
        outPreset = MakePresetSequenceComboTrack();
        return true;
    default:
        return false;
    }
}

const char* BuiltInBehaviorPresetSummary(int presetId, bool zh) noexcept {
    switch (presetId) {
    case kBuiltInPresetHitscanTrack:
        return zh ? "76 / 猎空 / 黑影 · 连续主干 + HybridPID + 1kHz GRU 纹理"
                  : "Hitscan tracking · ContinuousAnchor + HybridPID + 1kHz GRU texture";
    case kBuiltInPresetBeamTrack:
        return zh ? "查莉娅 / 秩序 / 温斯顿 · 极低 Y 轴回中 + 双腿承接 + HybridPID + 1kHz GRU"
                  : "Beam adhesion · Near-zero Y recenter + lower-body catch + HybridPID + 1kHz GRU";
    case kBuiltInPresetSniperFlick:
        return zh ? "黑百合 / 艾什 / 卡西迪 · 精密核心踢四肢 + Bezier + 1kHz GRU + 开火随挥"
                  : "Sniper flick · PrecisionCore limb guard + Bezier + 1kHz GRU + follow-through";
    case kBuiltInPresetFlick2ndHead:
        return zh ? "中远距两段修头 · 外段 Bezier / 内段 ResponseCurve + 1kHz GRU"
                  : "Two-stage head flick · Outer Bezier / Inner ResponseCurve + 1kHz GRU";
    case kBuiltInPresetMagneticBurst:
        return zh ? "霰弹 / 半自动磁吸 · ResponseCurve + 1kHz GRU + 相位抑制/预加速"
                  : "Magnetic burst · ResponseCurve + 1kHz GRU + phase pause/boost";
    case kBuiltInPresetAssistStaticAbc:
        return zh ? "最高隐蔽度 · Static 起手接管 (A->B->C) + ABCurves Neural + 1kHz GRU"
                  : "Stealth assist · Static takeover (A->B->C) + ABCurves Neural + 1kHz GRU";
    case kBuiltInPresetSkillProjectile:
        return zh ? "睡针 / 禁疗瓶 / 链钩 / 标枪 · HybridPID + Direct 300Hz Q16 零尾迹"
                  : "Skill projectile snap · Fast HybridPID + Direct 300Hz Q16";
    case kBuiltInPresetSequenceCombo:
        return zh ? "艾什连招 / 源氏斩 · 线性比例 ResponseCurve + Direct 300Hz Q16"
                  : "Sequence combo track · Proportional ResponseCurve + Direct 300Hz Q16";
    default:
        return "";
    }
}

} // namespace OW::Remake
