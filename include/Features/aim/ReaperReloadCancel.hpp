#pragma once

#include <cmath>
#include <cstdint>

namespace OW::AimControl {

// Non-blocking Reaper reload-cancel state machine: replaces the legacy 300ms blocking
// sleep on aimbot_thread so Triggerbot/Tracking/Flick remain responsive during reload.
struct ReaperReloadCancelState {
    bool pending = false;
    bool firedForReload = false;
    std::uint64_t dueMs = 0;
    std::uint64_t connectionEpoch = 0;
    std::uint64_t outputTransitionEpoch = 0;
};

struct ReaperReloadCancelInput {
    bool enabled = false;
    bool workersAndCameraReady = false;
    bool connected = false;
    bool isReaper = false;
    bool isReloading = false;
    bool ammoKnown = false;
    int currentAmmo = -1;
    std::uint64_t connectionEpoch = 0;
    std::uint64_t outputTransitionEpoch = 0;
    bool outputTransitionMatchesPending = true;
    std::uint64_t nowMs = 0;
    std::uint64_t delayMs = 550ULL;
};

// Advances the state machine by one tick. Returns true on the single tick where
// Melee should be pulsed to cancel Reaper's reload animation (only when explicitly
// enabled via Reaper's `reload-cancel` skill setting and after magazine ammo refills above 0).
inline bool StepReaperReloadCancel(ReaperReloadCancelState& state,
                                   const ReaperReloadCancelInput& in) noexcept {
    auto cancelPending = [&]() noexcept {
        state.pending = false;
        state.dueMs = 0;
        state.connectionEpoch = 0;
        state.outputTransitionEpoch = 0;
    };

    if (!in.enabled || !in.workersAndCameraReady || !in.connected ||
        in.connectionEpoch == 0 || !in.isReaper) {
        cancelPending();
        state.firedForReload = false;
        return false;
    }

    if (!in.isReloading) {
        cancelPending();
        state.firedForReload = false;
        return false;
    }

    if (!state.pending) {
        if (!state.firedForReload) {
            state.pending = true;
            state.dueMs = in.nowMs + in.delayMs;
            state.connectionEpoch = in.connectionEpoch;
            state.outputTransitionEpoch = in.outputTransitionEpoch;
        }
        return false;
    }

    if (state.connectionEpoch != in.connectionEpoch || !in.outputTransitionMatchesPending) {
        cancelPending();
        return false;
    }

    if (in.nowMs >= state.dueMs) {
        // Never abort Reaper's reload before OW2 refills magazine ammo (>0);
        // otherwise Melee interrupts reload at 0 ammo and triggers an infinite reload loop.
        if (in.ammoKnown && in.currentAmmo <= 0) {
            return false;
        }
        cancelPending();
        state.firedForReload = true;
        return true;
    }

    return false;
}

// Pure decision helper for Flick / Flick2nd in-hitbox assist stop:
// Stage 1 of Flick2nd (twoStageActive && !twoStageTriggerOpen) MUST NOT halt movement
// inside a hitbox before torsoReached unlocks Stage 2.
inline bool ShouldApplyFlickInHitboxStop(bool twoStageActive,
                                         bool twoStageTriggerOpen,
                                         bool contactBeforeMove,
                                         bool willFireFromContact,
                                         bool stopAssistInsideHitbox,
                                         bool ordinaryFlick,
                                         bool ordinaryMovementAllowed) noexcept {
    if (twoStageActive && !twoStageTriggerOpen) {
        return false;
    }
    return contactBeforeMove &&
           (willFireFromContact || stopAssistInsideHitbox ||
            (ordinaryFlick && !ordinaryMovementAllowed));
}

// Pure decision helper for delayed-shot timeout firing in MagneticTrigger / Flick:
// Timeout MUST still verify crosshair contact (hitBeforeMove), stage unlock, ray/tactical
// auto-fire permission, and weapon charge/ammo readiness (never blind-fire off target).
inline bool ShouldFireDelayedTimeout(bool fireCycleShotIssued,
                                     bool policyAllows,
                                     bool rayAndTacticalAllowed,
                                     bool hitBeforeMove,
                                     bool stageAllows,
                                     bool chargeAndAmmoAllows,
                                     bool delayedShotTimedOut) noexcept {
    return !fireCycleShotIssued &&
           policyAllows &&
           rayAndTacticalAllowed &&
           hitBeforeMove &&
           stageAllows &&
           chargeAndAmmoAllows &&
           delayedShotTimedOut;
}

// Pure decision helper for Tracking + SingleShot fire policy:
// Requires crosshair inside effective hitbox, auto-fire ray/tactical gate, and charge/ammo gate.
inline bool ShouldFireTrackingSingleShot(bool isSingleShotPolicy,
                                         bool insideEffectiveHitbox,
                                         bool autoFireRayAllowed,
                                         bool chargeAndAmmoAllows) noexcept {
    return isSingleShotPolicy &&
           insideEffectiveHitbox &&
           autoFireRayAllowed &&
           chargeAndAmmoAllows;
}

// Pure decision helper for Tracking held-fire button engagement:
// Never engages hold-fire before TargetDelayReady has elapsed.
inline bool ShouldHoldTrackingFire(bool workersAndCameraReady,
                                   bool targetDelayReady,
                                   bool autoFireRayAllowed,
                                   bool trackingChargeAllows,
                                   bool shouldHoldForWeapon) noexcept {
    return workersAndCameraReady &&
           targetDelayReady &&
           autoFireRayAllowed &&
           trackingChargeAllows &&
           shouldHoldForWeapon;
}

// Resolves weapon attack action index (0 = Primary, 1 = Secondary) for primary vs secondary Triggerbot.
inline int ResolveTriggerAttackAction(bool secondary, int configuredPrimaryAttack) noexcept {
    return secondary ? 1 : configuredPrimaryAttack;
}

// Non-blocking AntiAFK pulse state machine: replaces the legacy 1000ms blocking sleep on
// aimbot_thread so Triggerbot/Tracking/Flick remain responsive at full frame rate.
struct AntiAfkState {
    std::uint64_t lastPulseMs = 0;
    std::uint64_t connectionEpoch = 0;
    bool initializedForSession = false;
};

inline bool StepAntiAfk(AntiAfkState& state,
                        bool enabled,
                        bool workersAndCameraReady,
                        bool connected,
                        std::uint64_t connectionEpoch,
                        std::uint64_t nowMs,
                        std::uint64_t intervalMs = 1000ULL) noexcept {
    if (!enabled || !workersAndCameraReady || !connected || connectionEpoch == 0) {
        state = AntiAfkState{};
        return false;
    }
    if (!state.initializedForSession || state.connectionEpoch != connectionEpoch) {
        state.connectionEpoch = connectionEpoch;
        state.lastPulseMs = nowMs;
        state.initializedForSession = true;
        return true;
    }
    if (nowMs >= state.lastPulseMs && (nowMs - state.lastPulseMs) >= intervalMs) {
        state.lastPulseMs = nowMs;
        return true;
    }
    return false;
}

// Debounced, visibility- and team-safe Close-Range / AutoMelee gate:
// Note: Production close-range melee is owned by `AutoMelee` (`HeroSkills.cpp` /
// `AutoMelee.hpp`, 53 heroes), which supersedes calling this helper from
// `BehaviorController.cpp` so there is never a double-melee conflict. Retained
// here as a pure header-only decision helper covered by unit/property selftests.
// - Never melees teammates (e.g. Support healing low-HP allies at close range);
// - Never punches walls/shields in PreAim, ReactionDelayGate, ObservationVacuum, or BarrierOccluded;
// - Never punches burrowed Venture;
// - Evaluates true enemy body distance (never tactical PreHoldLanding floor offset);
// - Enforces a non-blocking cooldown debounce so PulseAction never stalls 300Hz aim every tick.
struct CloseRangeMeleeState {
    std::uint64_t lastPulseMs = 0;
    std::uint64_t connectionEpoch = 0;
    bool hasPulsed = false;
};

struct CloseRangeMeleeInput {
    bool autoMeleeEnabled = false;
    bool workersAndCameraReady = false;
    bool connected = false;
    std::uint64_t connectionEpoch = 0;
    bool candidateValid = false;
    bool targetAlive = false;
    bool targetIsEnemy = false;
    bool targetIsVentureBurrowed = false;
    bool candidateEngageable = false;
    float reactionRemainingMs = 0.0f;
    bool autoFireGateAllowed = false;
    float targetHealth = 0.0f;
    float meleeHealthThreshold = 0.0f;
    float trueEnemyDistance = 0.0f;
    float meleeDistanceThreshold = 0.0f;
    std::uint64_t nowMs = 0;
    std::uint64_t cooldownMs = 500ULL;
};

inline bool StepCloseRangeMelee(CloseRangeMeleeState& state,
                                const CloseRangeMeleeInput& in) noexcept {
    if (!in.workersAndCameraReady || !in.connected || in.connectionEpoch == 0) {
        state = CloseRangeMeleeState{};
        return false;
    }
    if (state.connectionEpoch != in.connectionEpoch) {
        state = CloseRangeMeleeState{};
        state.connectionEpoch = in.connectionEpoch;
    }
    if (!in.autoMeleeEnabled || !in.candidateValid || !in.targetAlive || !in.targetIsEnemy ||
        in.targetIsVentureBurrowed || !in.candidateEngageable ||
        !std::isfinite(in.reactionRemainingMs) || in.reactionRemainingMs > 0.0f ||
        !in.autoFireGateAllowed) {
        return false;
    }
    if (!std::isfinite(in.targetHealth) || in.targetHealth <= 0.0f ||
        !std::isfinite(in.meleeHealthThreshold) || in.targetHealth > in.meleeHealthThreshold) {
        return false;
    }
    if (!std::isfinite(in.trueEnemyDistance) || in.trueEnemyDistance < 0.0f ||
        !std::isfinite(in.meleeDistanceThreshold) || in.trueEnemyDistance > in.meleeDistanceThreshold) {
        return false;
    }
    if (state.hasPulsed &&
        (in.nowMs < state.lastPulseMs || (in.nowMs - state.lastPulseMs) < in.cooldownMs)) {
        return false;
    }
    state.lastPulseMs = in.nowMs;
    state.hasPulsed = true;
    return true;
}

}  // namespace OW::AimControl
