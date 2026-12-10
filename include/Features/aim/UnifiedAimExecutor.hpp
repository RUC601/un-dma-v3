#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <functional>
#include <limits>
#include <vector>

#include "Game/AimFirePhase.hpp"
#include "Game/AimHybridController.hpp"
#include "Game/AimKoi.hpp"
#include "Game/AimPlan.hpp"
#include "Game/AimResponseCurve.hpp"
#include "Game/BehaviorPreset.hpp"
#include "Utils/Types.hpp"
#include "output/OutputOwnership.hpp"
#include "output/Quantization.hpp"

namespace OW::Remake {

// Per-instance Bezier trajectory state (strictly owned by AimExecutorInstanceState,
// eliminating thread_local cross-contamination between Aim, Skill, and Sequence).
struct AimExecutorBezierState {
    std::vector<Vector3> controlPoints{};
    Vector3 lastTarget{};
    float t = 0.0f;
    float initialArcDeg = 0.0f;
    bool initialized = false;

    void Reset() noexcept {
        controlPoints.clear();
        lastTarget = {};
        t = 0.0f;
        initialArcDeg = 0.0f;
        initialized = false;
    }
};

// Tracks recently dispatched relative moves that have not yet appeared in the
// observed camera snapshot (prevents 250 Hz skill ticks from double-sending
// queued corrections during a 60 Hz camera update interval).
// Uses a timestamped FIFO queue so each packet ages out independently (preventing
// dropped packets from sticking permanently under continuous dispatching) and so
// direction reversals are never discarded when earlier packets arrive first.
struct AimExecutorInFlightTracker {
    static constexpr size_t kMaxEntries = 32;
    static constexpr uint64_t kExpiryMs = 100ULL;

    static constexpr uint64_t kMaxMeasuredLatencyMs = 48ULL;
    static constexpr uint64_t kDefaultMeasuredLatencyMs = 16ULL;

    struct Entry {
        Vector3 delta{};
        uint64_t sentMs = 0;
    };

    std::array<Entry, kMaxEntries> entries{};
    size_t head = 0;
    size_t count = 0;
    Vector3 lastObserved{};
    bool hasLastObserved = false;
    uint64_t observedLatencyMs = kDefaultMeasuredLatencyMs;
    bool hasObservedLatency = false;

    void Reset() noexcept {
        head = 0;
        count = 0;
        lastObserved = {};
        hasLastObserved = false;
        observedLatencyMs = kDefaultMeasuredLatencyMs;
        hasObservedLatency = false;
    }

    static float WrapRad(float value) noexcept {
        if (!std::isfinite(value))
            return 0.0f;
        return std::remainder(value, 2.0f * 3.14159265358979323846f);
    }

    static float ClampAlong(float value, float limit) noexcept {
        return std::clamp(value, (std::min)(0.0f, limit), (std::max)(0.0f, limit));
    }

    static void ConsumeAxisFifo(float& obsDelta, float& entryDelta) noexcept {
        if (obsDelta == 0.0f || entryDelta == 0.0f)
            return;
        if ((obsDelta > 0.0f) != (entryDelta > 0.0f))
            return;
        const float consumed = (std::min)(std::fabs(obsDelta), std::fabs(entryDelta));
        const float sign = (entryDelta > 0.0f) ? 1.0f : -1.0f;
        entryDelta -= sign * consumed;
        obsDelta -= sign * consumed;
        if (std::fabs(entryDelta) <= 1e-6f)
            entryDelta = 0.0f;
        if (std::fabs(obsDelta) <= 1e-6f)
            obsDelta = 0.0f;
    }

    void Reconcile(const Vector3& observed, uint64_t nowMs) noexcept {
        while (count > 0) {
            const Entry& front = entries[head];
            if (nowMs < front.sentMs || (nowMs - front.sentMs) >= kExpiryMs) {
                head = (head + 1) % kMaxEntries;
                --count;
            } else {
                break;
            }
        }

        // 2. Latency-anchored two-pass consumption:
        //    - Measure the real pipeline arrival delay L (clamped to <= kMaxMeasuredLatencyMs)
        //      from the first camera movement after the queue becomes non-empty.
        //    - Pass 1: Consume newest-first among entries with age >= L. Under zero-drop
        //      pipelines (any latency L in [0, 48ms]), only entries at the true arrival frontier
        //      have age >= L so normal in-flight packets are never prematurely aged out; under
        //      packet drops during continuous tracking, newer arrivals match recent >=L entries
        //      instead of conveyor-belting older dropped zombies forward past kExpiryMs.
        //    - Pass 2: Any leftover obsDelta (e.g. batched 60Hz multi-packet frame arrivals)
        //      consumes oldest-first (FIFO) among entries with age < L.
        if (hasLastObserved && count > 0) {
            float obsDx = observed.X - lastObserved.X;
            float obsDy = WrapRad(observed.Y - lastObserved.Y);
            if (!std::isfinite(obsDx)) obsDx = 0.0f;
            if (!std::isfinite(obsDy)) obsDy = 0.0f;
            if (std::fabs(obsDx) > 1e-6f || std::fabs(obsDy) > 1e-6f) {
                if (!hasObservedLatency) {
                    const uint64_t oldestSent = entries[head].sentMs;
                    const uint64_t measured = (nowMs >= oldestSent) ? (nowMs - oldestSent) : 0ULL;
                    observedLatencyMs = (measured <= kMaxMeasuredLatencyMs)
                        ? measured
                        : kDefaultMeasuredLatencyMs;
                    hasObservedLatency = true;
                }

                // Pass 1: newest-first among entries mature enough to have arrived (age >= observedLatencyMs).
                bool pass1ConsumedAny = false;
                for (size_t i = count; i-- > 0;) {
                    Entry& e = entries[(head + i) % kMaxEntries];
                    const uint64_t ageMs = (nowMs >= e.sentMs) ? (nowMs - e.sentMs) : 0ULL;
                    if (ageMs < observedLatencyMs)
                        continue;
                    const float beforeX = obsDx;
                    const float beforeY = obsDy;
                    ConsumeAxisFifo(obsDx, e.delta.X);
                    ConsumeAxisFifo(obsDy, e.delta.Y);
                    if (obsDx != beforeX || obsDy != beforeY)
                        pass1ConsumedAny = true;
                    if (obsDx == 0.0f && obsDy == 0.0f)
                        break;
                }

                // Pass 2: oldest-first FIFO for any remaining batched arrival with age < observedLatencyMs.
                if (obsDx != 0.0f || obsDy != 0.0f) {
                    uint64_t earliestPass2Age = observedLatencyMs;
                    bool pass2ConsumedAny = false;
                    for (size_t i = 0; i < count; ++i) {
                        Entry& e = entries[(head + i) % kMaxEntries];
                        const uint64_t ageMs = (nowMs >= e.sentMs) ? (nowMs - e.sentMs) : 0ULL;
                        if (ageMs >= observedLatencyMs)
                            continue;
                        const float beforeX = obsDx;
                        const float beforeY = obsDy;
                        ConsumeAxisFifo(obsDx, e.delta.X);
                        ConsumeAxisFifo(obsDy, e.delta.Y);
                        if (obsDx != beforeX || obsDy != beforeY) {
                            if (!pass2ConsumedAny)
                                earliestPass2Age = ageMs;
                            pass2ConsumedAny = true;
                        }
                        if (obsDx == 0.0f && obsDy == 0.0f)
                            break;
                    }
                    // If pipeline sped up (arrival happened strictly before observedLatencyMs with
                    // nothing mature in Pass 1), tighten observedLatencyMs downward.
                    if (!pass1ConsumedAny && pass2ConsumedAny && earliestPass2Age < observedLatencyMs) {
                        observedLatencyMs = earliestPass2Age;
                    }
                }

                // Compact any zeroed entries while preserving chronological order.
                size_t writeOffset = 0;
                for (size_t i = 0; i < count; ++i) {
                    const Entry e = entries[(head + i) % kMaxEntries];
                    if (std::fabs(e.delta.X) > 1e-6f || std::fabs(e.delta.Y) > 1e-6f) {
                        entries[(head + writeOffset) % kMaxEntries] = e;
                        ++writeOffset;
                    }
                }
                count = writeOffset;
                if (count == 0) {
                    hasObservedLatency = false;
                }
            }
        }
        if (count == 0) {
            hasObservedLatency = false;
        }
        lastObserved = observed;
        hasLastObserved = true;
    }

    Vector3 Outstanding(const Vector3& observed, uint64_t nowMs) noexcept {
        Reconcile(observed, nowMs);
        Vector3 sum{};
        for (size_t i = 0; i < count; ++i) {
            const Entry& e = entries[(head + i) % kMaxEntries];
            sum.X += e.delta.X;
            sum.Y += e.delta.Y;
        }
        if (!std::isfinite(sum.X)) sum.X = 0.0f;
        if (!std::isfinite(sum.Y)) sum.Y = 0.0f;
        sum.Z = 0.0f;
        return sum;
    }

    Vector3 ComputeUnsentDelta(const Vector3& observed,
                               const Vector3& proposed,
                               uint64_t nowMs) noexcept {
        const Vector3 outstanding = Outstanding(observed, nowMs);
        const Vector3 requested(
            proposed.X - observed.X,
            WrapRad(proposed.Y - observed.Y),
            0.0f);
        return Vector3(
            ClampAlong(requested.X - outstanding.X, requested.X),
            ClampAlong(requested.Y - outstanding.Y, requested.Y),
            0.0f);
    }

    void RecordDispatched(const Vector3& observed,
                          const Vector3& acceptedAngular,
                          uint64_t nowMs) noexcept {
        Reconcile(observed, nowMs);
        if (!std::isfinite(acceptedAngular.X) || !std::isfinite(acceptedAngular.Y))
            return;
        if (std::fabs(acceptedAngular.X) <= 1e-7f && std::fabs(acceptedAngular.Y) <= 1e-7f)
            return;
        if (count == kMaxEntries) {
            head = (head + 1) % kMaxEntries;
            --count;
        }
        const size_t tail = (head + count) % kMaxEntries;
        entries[tail] = Entry{ Vector3(acceptedAngular.X, acceptedAngular.Y, 0.0f), nowMs };
        ++count;
    }
};

// Strictly isolated per-consumer executor instance state.
// Aim (300 Hz), each Skill runtime (250 Hz), Sequence runtime, Genji combo, and
// Doomfist RocketPunch each own their own AimExecutorInstanceState instance.
struct AimExecutorInstanceState {
    static constexpr float kDefaultDeltaTimeSec = 1.0f / 144.0f;
    static constexpr float kMinDeltaTimeSec = 1.0f / 1000.0f;
    static constexpr float kMaxDeltaTimeSec = 0.1f;
    static constexpr float kVelocityEmaTauSec = 0.018f;

    AimHybrid::State hybrid{};
    AimKoi::State koi{};
    AimExecutorBezierState bezier{};

    int previousRuleMethod = -1;

    std::chrono::steady_clock::time_point lastTick{};
    float lastDtSec = kDefaultDeltaTimeSec;

    uint64_t targetKey = 0;
    uint64_t sessionGeneration = 0;
    uint64_t connectionEpoch = 0;
    int activePresetId = -1;
    bool contextInitialized = false;

    MouseMoveQuantizationState quantization{};
    AimExecutorInFlightTracker inFlight{};

    // Per-instance true dispatched program angular velocity EMA (rad/s).
    // Isolated from Aim's KinematicTailController so Skill/Sequence output never
    // races with or contaminates unrelated Aim/Trigger state.
    Vector3 dispatchedAngularVelRadPerSec{};
    uint64_t lastDispatchUs = 0;
    bool hasDispatchedVelocity = false;

    void ResetMotionKernels() noexcept {
        hybrid = {};
        koi = {};
        bezier.Reset();
    }

    void ResetClock() noexcept {
        lastTick = {};
        lastDtSec = kDefaultDeltaTimeSec;
    }

    void HoldClock() noexcept {
        ResetMotionKernels();
        lastTick = std::chrono::steady_clock::now();
        lastDtSec = kDefaultDeltaTimeSec;
    }

    void Reset() noexcept {
        ResetMotionKernels();
        previousRuleMethod = -1;
        ResetClock();
        targetKey = 0;
        sessionGeneration = 0;
        connectionEpoch = 0;
        activePresetId = -1;
        contextInitialized = false;
        ResetMouseMoveQuantizationState(quantization);
        inFlight.Reset();
        dispatchedAngularVelRadPerSec = {};
        lastDispatchUs = 0;
        hasDispatchedVelocity = false;
    }

    // Commits an accepted hardware angular delta (rad) back into the instance's
    // per-instance true dispatched velocity EMA.
    void CommitAcceptedCommand(const Vector3& acceptedAngularRad,
                               uint64_t dispatchMidUs = 0,
                               float fallbackDtSec = kDefaultDeltaTimeSec) noexcept {
        if (!std::isfinite(acceptedAngularRad.X) || !std::isfinite(acceptedAngularRad.Y)) {
            return;
        }
        float dtSec = (std::isfinite(fallbackDtSec) && fallbackDtSec > 1e-4f && fallbackDtSec <= 0.25f)
            ? fallbackDtSec
            : kDefaultDeltaTimeSec;
        if (dispatchMidUs != 0) {
            if (lastDispatchUs != 0 && dispatchMidUs > lastDispatchUs) {
                const float measured = static_cast<float>(dispatchMidUs - lastDispatchUs) * 1e-6f;
                if (measured > 1e-4f && measured <= 0.25f) {
                    dtSec = measured;
                } else if (measured > 0.25f) {
                    hasDispatchedVelocity = false;
                }
            }
            lastDispatchUs = dispatchMidUs;
        }
        const Vector3 instVel(acceptedAngularRad.X / dtSec, acceptedAngularRad.Y / dtSec, 0.0f);
        if (!std::isfinite(instVel.X) || !std::isfinite(instVel.Y)) {
            return;
        }
        if (!hasDispatchedVelocity) {
            dispatchedAngularVelRadPerSec = instVel;
            hasDispatchedVelocity = true;
        } else {
            const float alpha = std::clamp(1.0f - std::exp(-dtSec / kVelocityEmaTauSec), 0.01f, 1.0f);
            dispatchedAngularVelRadPerSec.X =
                dispatchedAngularVelRadPerSec.X * (1.0f - alpha) + instVel.X * alpha;
            dispatchedAngularVelRadPerSec.Y =
                dispatchedAngularVelRadPerSec.Y * (1.0f - alpha) + instVel.Y * alpha;
            dispatchedAngularVelRadPerSec.Z = 0.0f;
        }
    }
};

struct UnifiedAimStepInput {
    // Preset source: supply either a concrete presetOverride (plus optional behaviorRef local trim)
    // or a behaviorRef resolved by the caller/runtime preset resolver.
    const BehaviorPreset* presetOverride = nullptr;
    BehaviorPresetRef behaviorRef{};
    bool hasBehaviorRef = false;

    // Angles in Euler radians (X=pitch, Y=yaw, Z=0).
    // When targetAngleValid is false and hasCameraAndTargetPos is true, targetAngle is derived
    // cleanly from (cameraPos, targetWorldPos) wrapped relative to localAngle.
    Vector3 localAngle{};
    Vector3 targetAngle{};
    bool targetAngleValid = false;

    // Optional world positions for target angle derivation and live screen projection.
    Vector3 cameraPos{};
    Vector3 targetWorldPos{};
    bool hasCameraAndTargetPos = false;

    // Optional live screen projection for PurePixels / AngleThenPixels calibration.
    Matrix viewMatrix{};
    Vector2 screenSize{};
    bool hasScreenProjection = false;

    // Speed, phase, and axis scaling.
    float externalSpeedScale = 1.0f;    // e.g. (params.speedScale / 100.0f) * phase.trackingScale
    float yawScale = 1.0f;              // 0..2 (e.g. tracking.yawScale/100 * phase.yawScale)
    float pitchScale = 1.0f;            // 0..2 (e.g. tracking.pitchScale/100 * phase.pitchScale)
    bool horizontalOnly = false;        // Strict horizontal-only convergence (locks pitch BEFORE kernel + zeroes countY)
    bool directSnap = false;            // Single-shot snap (e.g. Genji dash-combo flick; skips multi-tick rule smoothing)
    float yawOffsetRad = 0.0f;          // Optional yaw offset (e.g. Genji dash-combo yaw jitter)

    // Timing & session context.
    float effectiveFovDeg = 15.0f;
    float deltaTimeOverrideSec = -1.0f; // > 0 for deterministic offline stepping; <= 0 uses instance steady_clock
    uint64_t sampleTimeUs = 0;
    uint64_t nowMs = 0;                 // Monotonic ms for in-flight deduplication
    uint64_t dispatchTimestampUs = 0;   // Optional monotonic us for velocity EMA
    uint64_t targetKey = 0;
    uint64_t sessionGeneration = 0;
    uint64_t connectionEpoch = 0;

    // Conversion & quantization parameters.
    float yawCountsPerRad = 0.0f;
    float pitchCountsPerRad = 0.0f;
    float effectiveGameSensitivity = 5.0f;
    bool forceNonZero = false;
    bool deduplicateInFlightMove = false;
    float nearWindowCounts = 4.0f;
    int moveTimeMs = -1;

    // Routing controls.
    bool acquireHeroSkillLease = false;
    uint64_t heroSkillTrailingSoftMuteUs = 25000ULL;
    bool recordIntentProgramSent = true;
    bool recordIntoAimKinematicTail = false; // MUST be false for Skill / Sequence!
    bool allowAbCurvesHandoff = false;       // True only for Aim when ABCurves 1kHz pacer is permitted
};

struct UnifiedAimStepResult {
    bool valid = false;
    bool abCurvesHandoffRequested = false;
    bool horizontalLocked = false;
    bool pixelCalibrationValid = false;
    bool usedPurePixels = false;
    bool dispatched = false;
    int resolvedRuleMethod = 0;
    float deltaTimeSec = 0.0f;

    BehaviorPreset resolvedPreset{};
    Vector3 localAngle{};
    Vector3 targetAngle{};
    Vector3 kernelTargetAngle{};
    Vector3 smoothedAngle{};
    Vector3 scaledOutputAngle{};
    Vector3 moveDeltaRad{};
    Vector3 acceptedAngularRad{};

    MouseMoveQuantizationOptions quantizationOptions{};
    MouseMoveQuantizationResult quantization{};
};

struct UnifiedAimDispatchCallbacks {
    // Optional preset resolver (defaults to built-in presets if null and presetOverride is null).
    std::function<BehaviorPreset(const BehaviorPresetRef&)> resolvePreset{};
    // Optional mouse move ownership arbiter (defaults to RuntimeMouseMoveOwnership() when null & acquireHeroSkillLease is true).
    MouseMoveOwnershipArbiter* ownershipArbiter = nullptr;
    // Required for live dispatch: executes quantized hardware move and returns MouseMoveQuantizationResult.
    std::function<MouseMoveQuantizationResult(const Vector3& deltaRad,
                                              int moveTimeMs,
                                              const MouseMoveQuantizationOptions& options)> sendMouseMove{};
    // Optional IntentEngine program-sent recorder.
    std::function<void(const Vector3& acceptedAngularRad, uint64_t dispatchMidUs)> recordIntentProgramSent{};
    // Optional Aim-only KinematicTail observer (only invoked when input.recordIntoAimKinematicTail is true).
    std::function<void(const Vector3& acceptedAngularRad, uint64_t dispatchMidUs)> recordAimKinematicTail{};
    // Optional monotonic microsecond clock (defaults to steady_clock when null).
    std::function<uint64_t()> monotonicNowUs{};
};

class UnifiedAimExecutor {
public:
    static constexpr float kPiF = 3.14159265358979323846f;
    static constexpr float kRadToDeg = 180.0f / kPiF;
    static constexpr float kDegToRad = kPiF / 180.0f;

    static float WrapAngleRad(float deltaRad) noexcept;
    static Vector3 DirectionFromAimEuler(const Vector3& eulerRad) noexcept;
    static Vector3 ComputeWrappedTargetEuler(const Vector3& cameraPos,
                                             const Vector3& targetWorldPos,
                                             const Vector3& localAngle) noexcept;

    // Populates calibrated screenErrorPixels & pureCountsPerPixel from live view-projection
    // matrix and calibrated counts/rad so CountConversionKind::PurePixels and AngleThenPixels
    // execute live across normal & scoped FOVs and both RH/LH projection handedness.
    // Returns true iff calibration succeeded; leaves pureCountsPerPixel zeroed on failure so
    // ConvertPurePixelErrorToCounts cleanly falls back to UnAngle.
    static bool PopulateCalibratedPixelConversion(
        MouseMoveQuantizationOptions& options,
        const Matrix& viewMatrix,
        const Vector2& screenSize,
        const Vector3& cameraPos,
        const Vector3& localAngle,
        const Vector3& stepDeltaRad,
        float yawCountsPerRad,
        float pitchCountsPerRad,
        float effectiveSensitivity) noexcept;

    // Advances the streamlined L3 rule trajectory planner (0=HybridPid,
    // 1=ResponseCurve/Koi, 2=Bezier) using exclusively `state` (zero thread_local state).
    static Vector3 AdvanceRuleKernel(AimExecutorInstanceState& state,
                                     const Vector3& localAngle,
                                     const Vector3& targetAngle,
                                     float speedScale,
                                     const AimPlan::Motion& rawMotion,
                                     float effectiveFovDeg,
                                     float deltaTimeSec,
                                     uint64_t sampleTimeUs) noexcept;

    // Stage 1: Resolves preset, runs instance-stateful L3 rule kernel, applies phase/axis/
    // horizontal-only scaling and optional in-flight deduplication, and builds
    // MouseMoveQuantizationOptions (including live PurePixels/AngleThenPixels calibration).
    // Does NOT advance state.quantization (avoiding double-quantization before SendMouseMove).
    static UnifiedAimStepResult PrepareStep(
        AimExecutorInstanceState& state,
        const UnifiedAimStepInput& in,
        const std::function<BehaviorPreset(const BehaviorPresetRef&)>& resolvePreset = {}) noexcept;

    // Stage 2 (offline): Runs exact conversion model (UnAngle / EdSinePitch / PurePixels /
    // AngleThenPixels) + Q16/float quantization on state.quantization, updates in-flight tracker,
    // and commits per-instance velocity EMA.
    static void QuantizeOffline(AimExecutorInstanceState& state,
                                const UnifiedAimStepInput& in,
                                UnifiedAimStepResult& step) noexcept;

    // Convenience pure offline single-step execution (PrepareStep + QuantizeOffline).
    static UnifiedAimStepResult StepOffline(
        AimExecutorInstanceState& state,
        const UnifiedAimStepInput& in,
        const std::function<BehaviorPreset(const BehaviorPresetRef&)>& resolvePreset = {}) noexcept;

    // Unified dispatch entry point using caller-supplied callbacks (used both by live
    // runtime wrappers and offline Mock-backed integration tests).
    static UnifiedAimStepResult ExecuteWithCallbacks(
        AimExecutorInstanceState& state,
        const UnifiedAimStepInput& in,
        const UnifiedAimDispatchCallbacks& callbacks) noexcept;
};

} // namespace OW::Remake
