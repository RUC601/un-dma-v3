#pragma once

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
    bool workersAndCameraReady = false;
    bool connected = false;
    bool isReaper = false;
    bool isReloading = false;
    std::uint64_t connectionEpoch = 0;
    std::uint64_t outputTransitionEpoch = 0;
    bool outputTransitionMatchesPending = true;
    std::uint64_t nowMs = 0;
    std::uint64_t delayMs = 300ULL;
};

// Advances the state machine by one tick. Returns true on the single tick where
// Melee should be pulsed to cancel Reaper's reload animation.
inline bool StepReaperReloadCancel(ReaperReloadCancelState& state,
                                   const ReaperReloadCancelInput& in) noexcept {
    auto cancelPending = [&]() noexcept {
        state.pending = false;
        state.dueMs = 0;
        state.connectionEpoch = 0;
        state.outputTransitionEpoch = 0;
    };

    if (!in.workersAndCameraReady || !in.connected || in.connectionEpoch == 0 || !in.isReaper) {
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

}  // namespace OW::AimControl
