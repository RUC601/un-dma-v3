#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>

#include "Features/aim/tactical/TacticalPrng.hpp"
#include "Game/BehaviorPreset.hpp"
#include "Game/IntentEngine.hpp"
#include "Utils/Types.hpp"

namespace OW::Tactical {

enum class TailProfile : uint8_t {
    None = 0,
    PostKillDropout = 1,
    TrackingRelease = 2,
    PostFireFollowThrough = 3,
};

struct PostKillInertiaConfig {
    bool enabled = true;
    float lagMinMs = 90.0f;      // Perception lag lower bound (ms)
    float lagMaxMs = 160.0f;     // Perception lag upper bound (ms)
    float decayTauMs = 55.0f;    // Exponential decay time constant (45-70ms)
    float minAngularRateRadPerSec = 0.015f;
    float maxAngularRateRadPerSec = 8.0f;
};

struct TailExitEligibility {
    bool normalKeyRelease = true;
    bool fromPreAimParked = false;
    bool fromStationaryOrDeadzone = false;
    bool fromInsideHitboxStop = false;
    bool abnormalExit = false;   // Reload, sequence preempt, timeout, disconnect, hero/scene change

    bool AllowsTrackingRelease() const noexcept {
        return normalKeyRelease &&
               !fromPreAimParked &&
               !fromStationaryOrDeadzone &&
               !fromInsideHitboxStop &&
               !abnormalExit;
    }
};

struct KinematicTailStep {
    bool active = false;
    bool inSubmitFence = false;
    bool yieldedToHumanResidual = false;
    bool yieldedToReverseIntent = false; // Mirror of yieldedToHumanResidual / explicit abort
    TailProfile profile = TailProfile::None;
    Vector3 angularDeltaRad{};           // Incremental Euler delta (X=pitch, Y=yaw) for this tick
    Vector3 angularVelRadPerSec{};       // Instantaneous Euler velocity (X=pitch, Y=yaw) for 1kHz channel
    float remainingMs = 0.0f;
    float decayFactor = 0.0f;
};

using PostKillInertiaStep = KinematicTailStep;

// Unified kinematic tail motion engine superseding PostKillInertiaController.
//
// Owns:
//   1. A single true dispatched program velocity EMA fed by BOTH traditional MoveAimDelta
//      outputs AND lock-free 1 kHz MicroTickOutputPacer emitted (dx, dy) packets.
//   2. A pre-fire velocity history ring (15-35 ms lookback) so post-fire follow-through
//      is immune to weapon recoil jump and last-frame inside-hitbox stops.
//   3. Three orthogonal tail profiles configured from BehaviorPreset::tailMotion:
//      - PostKillDropout (90-160ms perception lag + exponential decay)
//      - TrackingRelease (0 lag C1 Hermite deceleration, analytically clamped <= maxDeg)
//      - PostFireFollowThrough (mandatory 4-8ms submit fence + pre-fire frozen EMA +
//        pitch recoil scale + C1 Hermite glide + 15-50ms kill upgrade to PostKillDropout)
//   4. Zero-tug-of-war instant 1-frame yield reading raw IntentFrameSnapshot human
//      residual (cos(r, v_tail_hat) < 0.35), never relying on target-scoped reverseBreakTriggered.
class KinematicTailController {
public:
    static constexpr std::size_t kMicroTickSpscCapacity = 1024;
    static constexpr std::size_t kVelHistoryCapacity = 128;
    static constexpr float kPi = 3.14159265358979323846f;
    static constexpr float kDegToRad = kPi / 180.0f;
    static constexpr float kVelEmaTauSec = 0.018f;
    static constexpr float kHumanResidualYieldCosThreshold = 0.35f;
    static constexpr float kHumanResidualYieldNoiseFloorDeg = 0.05f;
    static constexpr float kPostFireFenceMinMs = 4.0f;
    static constexpr float kPostFireFenceMaxMs = 8.0f;
    static constexpr float kPostFireUpgradeMinMs = 15.0f;
    static constexpr float kPostFireUpgradeMaxMs = 50.0f;
    static constexpr uint64_t kPreFireLookbackMinUs = 15000ULL;
    static constexpr uint64_t kPreFireLookbackMaxUs = 35000ULL;
    static constexpr uint64_t kPreFireLookbackFallbackMaxUs = 60000ULL;
    static_assert((kMicroTickSpscCapacity & (kMicroTickSpscCapacity - 1)) == 0,
                  "kMicroTickSpscCapacity must be a power of two");

    explicit KinematicTailController(uint64_t seed = 0x51A9F0E3C7B28461ULL) noexcept
        : prng_(seed) {}

    KinematicTailController(const KinematicTailController&) = delete;
    KinematicTailController& operator=(const KinematicTailController&) = delete;

    void Seed(uint64_t seed) noexcept { prng_.Seed(seed); }

    void Reset() noexcept {
        Abort();
        hasObservedVel_ = false;
        trackedAngularVelRadPerSec_ = {};
        lastPacketTsUs_ = 0;
        lastQuietDecayUs_ = 0;
        syntheticClockUs_ = 0;
        pendingMicroCountAccumPitchRad_ = 0.0f;
        pendingMicroCountAccumYawRad_ = 0.0f;
        pendingMicroBucketStartUs_ = 0;
        pendingMicroHasAccum_ = false;
        velHistoryHead_ = 0;
        velHistoryCount_ = 0;
        for (auto& e : velHistory_)
            e = VelHistoryEntry{};
        // Consumer-side discard of any queued 1kHz SPSC packets.
        spscTail_.store(spscHead_.load(std::memory_order_acquire), std::memory_order_release);
    }

    // Aborts any active tail glide without wiping the velocity observer history.
    void Abort() noexcept {
        active_ = false;
        profile_ = TailProfile::None;
        initialVelRadPerSec_ = {};
        tailDirYaw_ = 0.0f;
        tailDirPitch_ = 0.0f;
        startMs_ = 0;
        lastStepMs_ = 0;
        fenceMs_ = 0.0f;
        sampledDurationMs_ = 0.0f;
        sampledTauMs_ = 55.0f;
        effectiveAlpha_ = 1.0f;
        prevHermiteU_ = 0.0f;
        shotTimeMs_ = 0;
        firedTargetKey_ = 0;
        firedTargetGen_ = 0;
        upgradedFromPostFire_ = false;
    }

    // Lock-free SPSC producer entry point: safe to invoke from the 1kHz MicroTickOutputPacer
    // worker thread on every actually emitted (dx, dy) packet.
    bool PushDispatchedMicroTick(int32_t dx,
                                 int32_t dy,
                                 uint64_t timestampUs,
                                 float yawCountsPerRad,
                                 float pitchCountsPerRad) noexcept {
        if (dx == 0 && dy == 0)
            return true;
        if (!std::isfinite(yawCountsPerRad) || yawCountsPerRad <= 0.0f ||
            !std::isfinite(pitchCountsPerRad) || pitchCountsPerRad <= 0.0f) {
            return false;
        }
        const std::size_t head = spscHead_.load(std::memory_order_relaxed);
        const std::size_t next = (head + 1u) & (kMicroTickSpscCapacity - 1u);
        if (next == spscTail_.load(std::memory_order_acquire)) {
            spscDroppedCount_.fetch_add(1u, std::memory_order_relaxed);
            return false;
        }
        spscRing_[head] = MicroTickPacket{ dx, dy, timestampUs, yawCountsPerRad, pitchCountsPerRad };
        spscHead_.store(next, std::memory_order_release);
        return true;
    }

    uint64_t MicroTickDroppedCount() const noexcept {
        return spscDroppedCount_.load(std::memory_order_relaxed);
    }

    // Consumer-side drain (called on 300Hz aim thread). Aggregates 1kHz emitted packets
    // into the single true dispatched program velocity EMA (ignored while tail is active
    // so tail output never self-inflates the velocity observer).
    std::size_t DrainDispatchedMicroTicks(uint64_t nowUs = 0) noexcept {
        std::size_t tail = spscTail_.load(std::memory_order_relaxed);
        const std::size_t head = spscHead_.load(std::memory_order_acquire);
        std::size_t drained = 0;

        while (tail != head) {
            const MicroTickPacket pkt = spscRing_[tail];
            tail = (tail + 1u) & (kMicroTickSpscCapacity - 1u);
            ++drained;

            if (active_)
                continue;
            if ((pkt.dx == 0 && pkt.dy == 0) ||
                !std::isfinite(pkt.yawCountsPerRad) || pkt.yawCountsPerRad <= 0.0f ||
                !std::isfinite(pkt.pitchCountsPerRad) || pkt.pitchCountsPerRad <= 0.0f) {
                continue;
            }

            // V3 sign convention: +countX drives yaw negative; +countY drives pitch positive.
            const float deltaPitchRad = static_cast<float>(pkt.dy) / pkt.pitchCountsPerRad;
            const float deltaYawRad = -static_cast<float>(pkt.dx) / pkt.yawCountsPerRad;
            if (!std::isfinite(deltaPitchRad) || !std::isfinite(deltaYawRad)) {
                continue;
            }
            const uint64_t pktTsUs = pkt.timestampUs != 0
                ? pkt.timestampUs
                : (lastPacketTsUs_ != 0 ? (lastPacketTsUs_ + 1000ULL) : 1000ULL);

            if (!pendingMicroHasAccum_) {
                pendingMicroHasAccum_ = true;
                pendingMicroBucketStartUs_ = pktTsUs;
                pendingMicroCountAccumPitchRad_ = deltaPitchRad;
                pendingMicroCountAccumYawRad_ = deltaYawRad;
                if (lastPacketTsUs_ == 0 || pktTsUs <= lastPacketTsUs_) {
                    // Seed baseline clock on first packet of a burst without dividing by 0.
                    lastPacketTsUs_ = (pktTsUs > 1000ULL) ? (pktTsUs - 1000ULL) : 0ULL;
                    lastQuietDecayUs_ = lastPacketTsUs_;
                }
            } else if (pktTsUs <= pendingMicroBucketStartUs_ + 500ULL) {
                // Coalesce sub-0.5ms same-timestamp packets.
                pendingMicroCountAccumPitchRad_ += deltaPitchRad;
                pendingMicroCountAccumYawRad_ += deltaYawRad;
            } else {
                // Flush previous packet/bucket using exact inter-packet dt.
                const uint64_t prevTs = pendingMicroBucketStartUs_;
                FlushMicroBucket(prevTs);
                pendingMicroHasAccum_ = true;
                pendingMicroBucketStartUs_ = pktTsUs;
                pendingMicroCountAccumPitchRad_ = deltaPitchRad;
                pendingMicroCountAccumYawRad_ = deltaYawRad;
            }
        }

        spscTail_.store(tail, std::memory_order_release);

        if (!active_ && pendingMicroHasAccum_) {
            const uint64_t flushTs = pendingMicroBucketStartUs_;
            FlushMicroBucket(flushTs);
        }

        // Smoothly decay true velocity EMA during quiet idle gaps (> 8 ms with no emitted packets)
        // WITHOUT overwriting lastPacketTsUs_ (preserving exact inter-packet dt for sparse packets)
        // and keeping pre-fire velocity history untouched for lookback queries.
        if (!active_ && hasObservedVel_ && nowUs != 0 && lastPacketTsUs_ != 0 &&
            nowUs > lastPacketTsUs_) {
            const uint64_t totalQuietUs = nowUs - lastPacketTsUs_;
            const uint64_t decayRefUs = lastQuietDecayUs_ > lastPacketTsUs_
                ? lastQuietDecayUs_ : lastPacketTsUs_;
            if (totalQuietUs >= 8000ULL && nowUs > decayRefUs) {
                const uint64_t stepQuietUs = nowUs - decayRefUs;
                const float quietSec = std::clamp(
                    static_cast<float>(stepQuietUs) * 1e-6f, 0.0f, 0.25f);
                const float decay = std::exp(-quietSec / kVelEmaTauSec);
                trackedAngularVelRadPerSec_.X *= decay;
                trackedAngularVelRadPerSec_.Y *= decay;
                trackedAngularVelRadPerSec_.Z = 0.0f;
                if (std::hypot(trackedAngularVelRadPerSec_.X, trackedAngularVelRadPerSec_.Y) < 1e-4f) {
                    trackedAngularVelRadPerSec_ = {};
                }
                lastQuietDecayUs_ = nowUs;
            }
        }

        return drained;
    }

    // Traditional dispatched output observer with explicit monotonic timestamp (us).
    void ObserveDispatchedAngularDelta(const Vector3& appliedAngleDeltaRad,
                                       uint64_t timestampUs,
                                       float fallbackDtSec = 0.0033f) noexcept {
        if (active_)
            return;
        if (!std::isfinite(appliedAngleDeltaRad.X) || !std::isfinite(appliedAngleDeltaRad.Y))
            return;

        float dtSec = fallbackDtSec;
        uint64_t effectiveTsUs = timestampUs;
        if (effectiveTsUs != 0) {
            if (lastPacketTsUs_ != 0 && effectiveTsUs > lastPacketTsUs_) {
                const float measuredDt = static_cast<float>(effectiveTsUs - lastPacketTsUs_) * 1e-6f;
                if (measuredDt > 1e-4f && measuredDt <= 0.25f) {
                    dtSec = measuredDt;
                } else if (measuredDt > 0.25f) {
                    // Long pause: re-anchor baseline as a fresh burst.
                    hasObservedVel_ = false;
                }
            }
            lastPacketTsUs_ = effectiveTsUs;
            lastQuietDecayUs_ = effectiveTsUs;
        } else {
            const float safeDt = (std::isfinite(dtSec) && dtSec > 1e-4f && dtSec <= 0.25f)
                ? dtSec : 0.0033f;
            syntheticClockUs_ += static_cast<uint64_t>(std::llround(safeDt * 1e6f));
            effectiveTsUs = syntheticClockUs_;
            lastPacketTsUs_ = effectiveTsUs;
            lastQuietDecayUs_ = effectiveTsUs;
            dtSec = safeDt;
        }

        UpdateVelocityEma(appliedAngleDeltaRad, dtSec, effectiveTsUs);
    }

    // Convenience / compatibility observer matching legacy PostKillInertiaController API.
    // Cancels any active dropout glide (new active tracking resumed) and updates true velocity EMA.
    void ObserveActiveTrackingStep(const Vector3& appliedAngleDeltaRad, float dtSec) noexcept {
        if (active_)
            Abort();
        if (!std::isfinite(dtSec) || dtSec <= 1e-4f || dtSec > 0.25f ||
            !std::isfinite(appliedAngleDeltaRad.X) || !std::isfinite(appliedAngleDeltaRad.Y)) {
            return;
        }
        syntheticClockUs_ += static_cast<uint64_t>(std::llround(dtSec * 1e6f));
        lastPacketTsUs_ = syntheticClockUs_;
        lastQuietDecayUs_ = syntheticClockUs_;
        UpdateVelocityEma(appliedAngleDeltaRad, dtSec, syntheticClockUs_);
    }

    // Profile 1: PostKillDropout (90-160ms visual recognition lag + exponential decay).
    bool BeginDropout(uint64_t nowMs, const PostKillInertiaConfig& cfg = {}) noexcept {
        if (!cfg.enabled || !hasObservedVel_) {
            Abort();
            return false;
        }
        return ArmPostKillDropoutFromVelocity(nowMs, trackedAngularVelRadPerSec_, cfg, false);
    }

    bool BeginDropout(uint64_t nowMs,
                      uint64_t nowUs,
                      const OW::Remake::TailMotionConfig& tailCfg) noexcept {
        DrainDispatchedMicroTicks(nowUs);
        PostKillInertiaConfig cfg{};
        cfg.enabled = tailCfg.postKillEnabled;
        cfg.lagMinMs = tailCfg.postKillLagMinMs;
        cfg.lagMaxMs = tailCfg.postKillLagMaxMs;
        cfg.decayTauMs = tailCfg.postKillDecayTauMs;
        return BeginDropout(nowMs, cfg);
    }

    // Profile 2: TrackingRelease (active key release, 0 visual lag, C1 Hermite envelope,
    // analytically clamped total displacement <= postReleaseMaxDeg by scaling alpha cleanly).
    bool BeginTrackingRelease(uint64_t nowMs,
                              uint64_t nowUs,
                              const OW::Remake::TailMotionConfig& tailCfg,
                              const TailExitEligibility& eligibility = {}) noexcept {
        DrainDispatchedMicroTicks(nowUs);
        if (!tailCfg.postReleaseEnabled || !eligibility.AllowsTrackingRelease() || !hasObservedVel_) {
            Abort();
            return false;
        }

        const float rawAlpha = std::isfinite(tailCfg.postReleaseAlpha)
            ? std::clamp(tailCfg.postReleaseAlpha, 0.0f, 1.0f) : 0.50f;
        const float rawDurMs = std::isfinite(tailCfg.postReleaseDurationMs)
            ? std::clamp(tailCfg.postReleaseDurationMs, 0.0f, 250.0f) : 42.0f;
        const float rawMaxDeg = std::isfinite(tailCfg.postReleaseMaxDeg)
            ? std::clamp(tailCfg.postReleaseMaxDeg, 0.0f, 5.0f) : 0.55f;

        if (rawAlpha <= 1e-4f || rawDurMs < 2.0f || rawMaxDeg <= 1e-4f) {
            Abort();
            return false;
        }

        const float baseSpeed = std::hypot(trackedAngularVelRadPerSec_.X, trackedAngularVelRadPerSec_.Y);
        constexpr float kMinReleaseRateRadPerSec = 0.025f;
        constexpr float kMaxSourceRateRadPerSec = 10.0f;
        if (!std::isfinite(baseSpeed) || baseSpeed < kMinReleaseRateRadPerSec) {
            Abort();
            return false;
        }

        const float clampedSourceScale = baseSpeed > kMaxSourceRateRadPerSec
            ? (kMaxSourceRateRadPerSec / baseSpeed) : 1.0f;
        const Vector3 sourceVel(
            trackedAngularVelRadPerSec_.X * clampedSourceScale,
            trackedAngularVelRadPerSec_.Y * clampedSourceScale,
            0.0f);
        const float sourceSpeed = std::hypot(sourceVel.X, sourceVel.Y);

        // Analytic Hermite displacement: integral_0^T alpha * w0 * (1 - 3u^2 + 2u^3) dt = 0.5 * alpha * w0 * T
        const float durationSec = rawDurMs * 0.001f;
        const float maxDispRad = rawMaxDeg * kDegToRad;
        const float rawDispRad = 0.5f * rawAlpha * sourceSpeed * durationSec;
        float alphaEff = rawAlpha;
        if (rawDispRad > maxDispRad && rawDispRad > 1e-6f) {
            alphaEff = rawAlpha * (maxDispRad / rawDispRad);
        }

        const Vector3 initVel(sourceVel.X * alphaEff, sourceVel.Y * alphaEff, 0.0f);
        const float initSpeed = std::hypot(initVel.X, initVel.Y);
        if (!std::isfinite(initSpeed) || initSpeed < 1e-4f) {
            Abort();
            return false;
        }

        active_ = true;
        profile_ = TailProfile::TrackingRelease;
        initialVelRadPerSec_ = initVel;
        tailDirPitch_ = initVel.X / initSpeed;
        tailDirYaw_ = initVel.Y / initSpeed;
        startMs_ = nowMs;
        lastStepMs_ = nowMs;
        fenceMs_ = 0.0f;
        sampledDurationMs_ = rawDurMs;
        sampledTauMs_ = rawDurMs;
        effectiveAlpha_ = alphaEff;
        prevHermiteU_ = 0.0f;
        shotTimeMs_ = 0;
        firedTargetKey_ = 0;
        firedTargetGen_ = 0;
        upgradedFromPostFire_ = false;
        return true;
    }

    // Profile 3: PostFireFollowThrough (Flick / Flick2nd / MagneticTrigger post-fire glide).
    // - Mandatory 4-8ms post-fire submit fence (0 glide displacement during fence)
    // - Freezes pre-fire 15-35ms true velocity EMA (immune to weapon recoil jump)
    // - Applies postFirePitchRecoilScale to pitch
    // - C1 Hermite deceleration analytically clamped <= postFireMaxDeg
    bool BeginPostFireFollowThrough(uint64_t nowMs,
                                    uint64_t nowUs,
                                    const OW::Remake::TailMotionConfig& tailCfg,
                                    uint64_t firedTargetKey = 0,
                                    uint64_t firedTargetGen = 0) noexcept {
        DrainDispatchedMicroTicks(nowUs);
        if (!tailCfg.postFireEnabled) {
            Abort();
            return false;
        }

        Vector3 frozenVel{};
        if (!SamplePreFireVelocity(nowUs, frozenVel)) {
            Abort();
            return false;
        }

        const float rawFenceMs = std::isfinite(tailCfg.postFireSubmitFenceMs)
            ? tailCfg.postFireSubmitFenceMs : 5.0f;
        const float fenceMs = std::clamp(rawFenceMs, kPostFireFenceMinMs, kPostFireFenceMaxMs);
        const float rawAlpha = std::isfinite(tailCfg.postFireAlpha)
            ? std::clamp(tailCfg.postFireAlpha, 0.0f, 1.0f) : 0.32f;
        const float rawDurMs = std::isfinite(tailCfg.postFireDurationMs)
            ? std::clamp(tailCfg.postFireDurationMs, 0.0f, 200.0f) : 32.0f;
        const float pitchScale = std::isfinite(tailCfg.postFirePitchRecoilScale)
            ? std::clamp(tailCfg.postFirePitchRecoilScale, 0.0f, 1.0f) : 0.35f;
        const float rawMaxDeg = std::isfinite(tailCfg.postFireMaxDeg)
            ? std::clamp(tailCfg.postFireMaxDeg, 0.0f, 5.0f) : 0.45f;

        if (rawAlpha <= 1e-4f || rawDurMs < 2.0f || rawMaxDeg <= 1e-4f) {
            Abort();
            return false;
        }

        // Apply pitch recoil scale BEFORE analytic speed & displacement capping.
        Vector3 scaledSource(frozenVel.X * pitchScale, frozenVel.Y, 0.0f);
        const float rawSourceSpeed = std::hypot(scaledSource.X, scaledSource.Y);
        constexpr float kMinPostFireRateRadPerSec = 0.025f;
        constexpr float kMaxPostFireSourceRateRadPerSec = 12.0f;
        if (!std::isfinite(rawSourceSpeed) || rawSourceSpeed < kMinPostFireRateRadPerSec) {
            Abort();
            return false;
        }
        if (rawSourceSpeed > kMaxPostFireSourceRateRadPerSec) {
            const float clampScale = kMaxPostFireSourceRateRadPerSec / rawSourceSpeed;
            scaledSource.X *= clampScale;
            scaledSource.Y *= clampScale;
        }
        const float sourceSpeed = std::hypot(scaledSource.X, scaledSource.Y);

        const float durationSec = rawDurMs * 0.001f;
        const float maxDispRad = rawMaxDeg * kDegToRad;
        const float rawDispRad = 0.5f * rawAlpha * sourceSpeed * durationSec;
        float alphaEff = rawAlpha;
        if (rawDispRad > maxDispRad && rawDispRad > 1e-6f) {
            alphaEff = rawAlpha * (maxDispRad / rawDispRad);
        }

        const Vector3 initVel(scaledSource.X * alphaEff, scaledSource.Y * alphaEff, 0.0f);
        const float initSpeed = std::hypot(initVel.X, initVel.Y);
        if (!std::isfinite(initSpeed) || initSpeed < 1e-4f) {
            Abort();
            return false;
        }

        active_ = true;
        profile_ = TailProfile::PostFireFollowThrough;
        initialVelRadPerSec_ = initVel;
        tailDirPitch_ = initVel.X / initSpeed;
        tailDirYaw_ = initVel.Y / initSpeed;
        startMs_ = nowMs;
        lastStepMs_ = nowMs;
        fenceMs_ = fenceMs;
        sampledDurationMs_ = rawDurMs;
        sampledTauMs_ = rawDurMs;
        effectiveAlpha_ = alphaEff;
        prevHermiteU_ = 0.0f;
        shotTimeMs_ = nowMs;
        firedTargetKey_ = firedTargetKey;
        firedTargetGen_ = firedTargetGen;
        upgradedFromPostFire_ = false;
        return true;
    }

    // Seamless handoff upgrade: if the fired target dies within 15-50ms of shot submission
    // while PostFireFollowThrough is active, upgrades smoothly into PostKillDropout using
    // the exact instantaneous remaining angular velocity (C0 velocity continuity, zero jump).
    bool TryUpgradePostFireToPostKill(uint64_t nowMs,
                                      const OW::Remake::TailMotionConfig& tailCfg) noexcept {
        if (!active_ || profile_ != TailProfile::PostFireFollowThrough || !tailCfg.postKillEnabled)
            return false;
        if (nowMs < shotTimeMs_)
            return false;
        const float sinceShotMs = static_cast<float>(nowMs - shotTimeMs_);
        if (sinceShotMs < kPostFireUpgradeMinMs || sinceShotMs > kPostFireUpgradeMaxMs)
            return false;

        const Vector3 instVel = InstantaneousVelocityAt(nowMs);
        PostKillInertiaConfig pkCfg{};
        pkCfg.enabled = tailCfg.postKillEnabled;
        pkCfg.lagMinMs = tailCfg.postKillLagMinMs;
        pkCfg.lagMaxMs = tailCfg.postKillLagMaxMs;
        pkCfg.decayTauMs = tailCfg.postKillDecayTauMs;
        return ArmPostKillDropoutFromVelocity(nowMs, instVel, pkCfg, true);
    }

    // Primary production Step: evaluates raw human residual directly from IntentFrameSnapshot
    // (NEVER reading target-scoped reverseBreakTriggered) and aborts in 1 frame whenever
    // cos(r, v_tail_hat) < 0.35.
    KinematicTailStep Step(uint64_t nowMs,
                           float dtSec,
                           const IntentFrameSnapshot& intentSnap) noexcept {
        if (!active_)
            return {};

        bool aboveNoise = false;
        const float cosAlign = intentSnap.ResidualAlignmentWith(
            tailDirYaw_,
            tailDirPitch_,
            kHumanResidualYieldNoiseFloorDeg,
            &aboveNoise);
        if (aboveNoise && cosAlign < kHumanResidualYieldCosThreshold) {
            KinematicTailStep out{};
            out.profile = profile_;
            out.yieldedToHumanResidual = true;
            out.yieldedToReverseIntent = true;
            Abort();
            return out;
        }
        return StepInternal(nowMs, dtSec);
    }

    // Legacy / explicit-abort overload (preserves backwards compatibility with unit tests).
    KinematicTailStep Step(uint64_t nowMs,
                           float dtSec,
                           bool explicitAbort) noexcept {
        if (!active_)
            return {};
        if (explicitAbort) {
            KinematicTailStep out{};
            out.profile = profile_;
            out.yieldedToHumanResidual = true;
            out.yieldedToReverseIntent = true;
            Abort();
            return out;
        }
        return StepInternal(nowMs, dtSec);
    }

    // Computes exact instantaneous angular velocity (rad/s) at nowMs without mutating state.
    Vector3 InstantaneousVelocityAt(uint64_t nowMs) const noexcept {
        if (!active_ || nowMs < startMs_)
            return {};
        const float elapsedMs = static_cast<float>(nowMs - startMs_);
        if (profile_ == TailProfile::PostKillDropout) {
            if (elapsedMs >= sampledDurationMs_)
                return {};
            const float decay = std::exp(-elapsedMs / sampledTauMs_);
            return Vector3(
                initialVelRadPerSec_.X * decay,
                initialVelRadPerSec_.Y * decay,
                0.0f);
        }
        if (profile_ == TailProfile::TrackingRelease ||
            profile_ == TailProfile::PostFireFollowThrough) {
            if (elapsedMs < fenceMs_)
                return {};
            const float glideElapsedMs = elapsedMs - fenceMs_;
            if (glideElapsedMs >= sampledDurationMs_ || sampledDurationMs_ <= 1e-4f)
                return {};
            const float u = std::clamp(glideElapsedMs / sampledDurationMs_, 0.0f, 1.0f);
            const float h = HermiteEnvelope(u);
            return Vector3(
                initialVelRadPerSec_.X * h,
                initialVelRadPerSec_.Y * h,
                0.0f);
        }
        return {};
    }

    bool Active() const noexcept { return active_; }
    TailProfile ActiveProfile() const noexcept { return profile_; }
    bool UpgradedFromPostFire() const noexcept { return upgradedFromPostFire_; }

    // Pure policy predicate determining whether active aim behaviors (Flick / Magnetic / Tracking)
    // must yield to an in-flight PostFireFollowThrough (or its 15-50ms PostKillDropout upgrade)
    // during the same key hold (!tailSawKeyUp). Releasing and re-pressing the key (tailSawKeyUp)
    // or yielding to a human residual immediately ends the yield.
    static constexpr bool ShouldYieldBehaviorToPostFireTail(
        bool tailActive,
        TailProfile profile,
        bool upgradedFromPostFire,
        bool tailSawKeyUp) noexcept {
        if (!tailActive || tailSawKeyUp)
            return false;
        return profile == TailProfile::PostFireFollowThrough ||
               (profile == TailProfile::PostKillDropout && upgradedFromPostFire);
    }

    bool ShouldYieldBehaviorToPostFireTail(bool tailSawKeyUp) const noexcept {
        return ShouldYieldBehaviorToPostFireTail(
            active_, profile_, upgradedFromPostFire_, tailSawKeyUp);
    }
    float SampledLagMs() const noexcept { return sampledDurationMs_; }
    float SampledDurationMs() const noexcept { return sampledDurationMs_; }
    float SampledTauMs() const noexcept { return sampledTauMs_; }
    float SubmitFenceMs() const noexcept { return fenceMs_; }
    float EffectiveAlpha() const noexcept { return effectiveAlpha_; }
    uint64_t ShotTimeMs() const noexcept { return shotTimeMs_; }
    uint64_t FiredTargetKey() const noexcept { return firedTargetKey_; }
    uint64_t FiredTargetGen() const noexcept { return firedTargetGen_; }
    Vector3 CurrentTrackedVelocityRadPerSec() const noexcept { return trackedAngularVelRadPerSec_; }
    Vector3 ActiveInitialVelocityRadPerSec() const noexcept { return initialVelRadPerSec_; }
    bool HasObservedVelocity() const noexcept { return hasObservedVel_; }

private:
    struct MicroTickPacket {
        int32_t dx = 0;
        int32_t dy = 0;
        uint64_t timestampUs = 0;
        float yawCountsPerRad = 0.0f;
        float pitchCountsPerRad = 0.0f;
    };

    struct VelHistoryEntry {
        uint64_t timestampUs = 0;
        Vector3 velRadPerSec{};
        bool valid = false;
    };

    static float HermiteEnvelope(float u) noexcept {
        const float u2 = u * u;
        return 1.0f - 3.0f * u2 + 2.0f * u2 * u;
    }

    // Exact antiderivative of HermiteEnvelope: H(0) = 0, H(1) = 0.5, H'(u) = 1 - 3u^2 + 2u^3.
    static float HermiteIntegral(float u) noexcept {
        const float u2 = u * u;
        return u - u2 * u + 0.5f * u2 * u2;
    }

    void FlushMicroBucket(uint64_t bucketTsUs) noexcept {
        pendingMicroHasAccum_ = false;
        const Vector3 delta(pendingMicroCountAccumPitchRad_, pendingMicroCountAccumYawRad_, 0.0f);
        pendingMicroCountAccumPitchRad_ = 0.0f;
        pendingMicroCountAccumYawRad_ = 0.0f;
        if (!std::isfinite(delta.X) || !std::isfinite(delta.Y))
            return;

        float dtSec = 0.001f;
        if (lastPacketTsUs_ != 0 && bucketTsUs > lastPacketTsUs_) {
            const float measured = static_cast<float>(bucketTsUs - lastPacketTsUs_) * 1e-6f;
            if (measured > 0.25f) {
                hasObservedVel_ = false;
                dtSec = 0.001f;
            } else {
                dtSec = std::clamp(measured, 0.0005f, 0.25f);
            }
        }
        lastPacketTsUs_ = bucketTsUs;
        lastQuietDecayUs_ = bucketTsUs;
        UpdateVelocityEma(delta, dtSec, bucketTsUs);
    }

    void UpdateVelocityEma(const Vector3& appliedAngleDeltaRad,
                           float dtSec,
                           uint64_t timestampUs) noexcept {
        if (!std::isfinite(dtSec) || dtSec <= 1e-4f || dtSec > 0.25f ||
            !std::isfinite(appliedAngleDeltaRad.X) || !std::isfinite(appliedAngleDeltaRad.Y)) {
            return;
        }
        const Vector3 instVel(appliedAngleDeltaRad.X / dtSec, appliedAngleDeltaRad.Y / dtSec, 0.0f);
        if (!std::isfinite(instVel.X) || !std::isfinite(instVel.Y))
            return;

        if (!hasObservedVel_) {
            trackedAngularVelRadPerSec_ = instVel;
            hasObservedVel_ = true;
        } else {
            // Framerate-independent EMA (~18ms time constant) so 60Hz, 300Hz, and 1kHz
            // converge to the exact same physical angular velocity.
            const float alpha = std::clamp(1.0f - std::exp(-dtSec / kVelEmaTauSec), 0.01f, 1.0f);
            trackedAngularVelRadPerSec_.X =
                trackedAngularVelRadPerSec_.X * (1.0f - alpha) + instVel.X * alpha;
            trackedAngularVelRadPerSec_.Y =
                trackedAngularVelRadPerSec_.Y * (1.0f - alpha) + instVel.Y * alpha;
            trackedAngularVelRadPerSec_.Z = 0.0f;
        }

        AppendVelHistory(timestampUs, trackedAngularVelRadPerSec_);
    }

    void AppendVelHistory(uint64_t timestampUs, const Vector3& vel) noexcept {
        if (velHistoryCount_ == kVelHistoryCapacity) {
            velHistoryHead_ = (velHistoryHead_ + 1u) % kVelHistoryCapacity;
            --velHistoryCount_;
        }
        const std::size_t slot = (velHistoryHead_ + velHistoryCount_) % kVelHistoryCapacity;
        velHistory_[slot] = VelHistoryEntry{ timestampUs, vel, true };
        ++velHistoryCount_;
    }

    // Freezes pre-fire velocity EMA from [15ms, 35ms] prior to shot submission
    // so recoil jump and last-frame inside-hitbox stops never contaminate post-fire glide.
    bool SamplePreFireVelocity(uint64_t nowUs, Vector3& outVel) const noexcept {
        if (!hasObservedVel_)
            return false;
        if (velHistoryCount_ == 0) {
            outVel = trackedAngularVelRadPerSec_;
            return true;
        }

        const uint64_t refNowUs = nowUs != 0 ? nowUs : lastPacketTsUs_;
        if (refNowUs == 0) {
            outVel = trackedAngularVelRadPerSec_;
            return true;
        }

        // 1. Prefer the newest sample strictly inside the [15ms, 35ms] pre-fire lookback window.
        bool foundInWindow = false;
        Vector3 bestInWindow{};
        // 2. Fallback: closest sample older than 35ms within (35ms, 60ms].
        bool foundOlderFallback = false;
        uint64_t bestOlderAgeUs = UINT64_MAX;
        Vector3 bestOlderVel{};
        // 3. Last resort for very short (<15ms) flicks: oldest available sample strictly < 15ms old
        //    (never reach back into unrelated >60ms stale history).
        bool foundShortFlick = false;
        Vector3 shortFlickVel{};

        for (std::size_t i = 0; i < velHistoryCount_; ++i) {
            const std::size_t idx = (velHistoryHead_ + i) % kVelHistoryCapacity;
            const auto& entry = velHistory_[idx];
            if (!entry.valid || entry.timestampUs == 0 || entry.timestampUs > refNowUs)
                continue;
            const uint64_t ageUs = refNowUs - entry.timestampUs;
            if (ageUs > kPreFireLookbackFallbackMaxUs)
                continue;
            if (ageUs >= kPreFireLookbackMinUs && ageUs <= kPreFireLookbackMaxUs) {
                foundInWindow = true;
                bestInWindow = entry.velRadPerSec;
            } else if (ageUs > kPreFireLookbackMaxUs) {
                if (ageUs < bestOlderAgeUs) {
                    bestOlderAgeUs = ageUs;
                    foundOlderFallback = true;
                    bestOlderVel = entry.velRadPerSec;
                }
            } else if (!foundShortFlick) {
                foundShortFlick = true;
                shortFlickVel = entry.velRadPerSec;
            }
        }

        if (foundInWindow) {
            outVel = bestInWindow;
            return true;
        }
        if (foundOlderFallback) {
            outVel = bestOlderVel;
            return true;
        }
        if (foundShortFlick) {
            outVel = shortFlickVel;
            return true;
        }
        outVel = trackedAngularVelRadPerSec_;
        return true;
    }

    bool ArmPostKillDropoutFromVelocity(uint64_t nowMs,
                                        const Vector3& sourceVel,
                                        const PostKillInertiaConfig& cfg,
                                        bool fromPostFireUpgrade) noexcept {
        const float safeMinRate = std::isfinite(cfg.minAngularRateRadPerSec)
            ? (std::max)(1e-4f, cfg.minAngularRateRadPerSec) : 0.015f;
        const float safeMaxRate = std::isfinite(cfg.maxAngularRateRadPerSec)
            ? (std::max)(safeMinRate, cfg.maxAngularRateRadPerSec) : 8.0f;
        const float rate = std::hypot(sourceVel.X, sourceVel.Y);
        if (!std::isfinite(rate) || rate < safeMinRate) {
            if (!fromPostFireUpgrade)
                Abort();
            return false;
        }
        const float clampedScale = rate > safeMaxRate ? (safeMaxRate / rate) : 1.0f;
        const Vector3 initVel(sourceVel.X * clampedScale, sourceVel.Y * clampedScale, 0.0f);
        const float initSpeed = std::hypot(initVel.X, initVel.Y);
        if (!std::isfinite(initSpeed) || initSpeed <= 1e-6f) {
            if (!fromPostFireUpgrade)
                Abort();
            return false;
        }

        const float rawLagMin = std::isfinite(cfg.lagMinMs)
            ? std::clamp(cfg.lagMinMs, 0.0f, 1000.0f) : 90.0f;
        const float rawLagMax = std::isfinite(cfg.lagMaxMs)
            ? std::clamp(cfg.lagMaxMs, 0.0f, 1000.0f) : 160.0f;
        const float lo = (std::min)(rawLagMin, rawLagMax);
        const float hi = (std::max)(rawLagMin, rawLagMax);
        const float sampledLag = prng_.NextUniform(lo, hi);

        const float rawTau = std::isfinite(cfg.decayTauMs) ? cfg.decayTauMs : 55.0f;
        const float tauBase = std::clamp(rawTau, 10.0f, 250.0f);
        const float tauJitter = (std::min)(8.0f, tauBase * 0.14f);
        const float sampledTau = std::clamp(
            prng_.NextUniform(tauBase - tauJitter, tauBase + tauJitter), 10.0f, 250.0f);

        active_ = true;
        profile_ = TailProfile::PostKillDropout;
        initialVelRadPerSec_ = initVel;
        tailDirPitch_ = initVel.X / initSpeed;
        tailDirYaw_ = initVel.Y / initSpeed;
        startMs_ = nowMs;
        lastStepMs_ = nowMs;
        fenceMs_ = 0.0f;
        sampledDurationMs_ = sampledLag;
        sampledTauMs_ = sampledTau;
        effectiveAlpha_ = 1.0f;
        upgradedFromPostFire_ = fromPostFireUpgrade;
        if (!fromPostFireUpgrade) {
            shotTimeMs_ = 0;
            firedTargetKey_ = 0;
            firedTargetGen_ = 0;
        }
        return true;
    }

    KinematicTailStep StepInternal(uint64_t nowMs, float dtSec) noexcept {
        KinematicTailStep out{};
        out.profile = profile_;
        if (!active_ || nowMs < startMs_) {
            Abort();
            return out;
        }

        const float elapsedMs = static_cast<float>(nowMs - startMs_);
        const float totalDurationMs = fenceMs_ + sampledDurationMs_;
        if (!std::isfinite(elapsedMs) || !std::isfinite(totalDurationMs) ||
            elapsedMs >= totalDurationMs) {
            Abort();
            return out;
        }

        const float safeDt = (std::isfinite(dtSec) && dtSec > 0.0f)
            ? std::clamp(dtSec, 0.0005f, 0.050f)
            : (nowMs > lastStepMs_
                ? std::clamp(static_cast<float>(nowMs - lastStepMs_) / 1000.0f, 0.0005f, 0.050f)
                : 0.0033f);
        lastStepMs_ = nowMs;

        if (profile_ == TailProfile::PostKillDropout) {
            const float decay = std::exp(-elapsedMs / sampledTauMs_);
            out.active = true;
            out.decayFactor = decay;
            out.remainingMs = (std::max)(0.0f, sampledDurationMs_ - elapsedMs);
            out.angularVelRadPerSec = Vector3(
                initialVelRadPerSec_.X * decay,
                initialVelRadPerSec_.Y * decay,
                0.0f);
            out.angularDeltaRad = Vector3(
                out.angularVelRadPerSec.X * safeDt,
                out.angularVelRadPerSec.Y * safeDt,
                0.0f);
            return out;
        }

        // TrackingRelease & PostFireFollowThrough: optional fence + C1 Hermite deceleration.
        if (elapsedMs < fenceMs_) {
            out.active = true;
            out.inSubmitFence = true;
            out.decayFactor = 0.0f;
            out.remainingMs = (std::max)(0.0f, totalDurationMs - elapsedMs);
            out.angularDeltaRad = {};
            out.angularVelRadPerSec = {};
            return out;
        }

        const float glideElapsedMs = elapsedMs - fenceMs_;
        if (sampledDurationMs_ <= 1e-4f || glideElapsedMs >= sampledDurationMs_) {
            Abort();
            return out;
        }

        const float u1 = std::clamp(glideElapsedMs / sampledDurationMs_, prevHermiteU_, 1.0f);
        const float u0 = prevHermiteU_;
        prevHermiteU_ = u1;

        const float h = HermiteEnvelope(u1);
        const float integralStep = (std::max)(0.0f, HermiteIntegral(u1) - HermiteIntegral(u0));
        const float durationSec = sampledDurationMs_ * 0.001f;

        out.active = true;
        out.inSubmitFence = false;
        out.decayFactor = h;
        out.remainingMs = (std::max)(0.0f, sampledDurationMs_ - glideElapsedMs);
        out.angularVelRadPerSec = Vector3(
            initialVelRadPerSec_.X * h,
            initialVelRadPerSec_.Y * h,
            0.0f);
        // Exact interval integration over [u0, u1]: guarantees discrete sum <= analytic cap
        // regardless of frame rate (60Hz / 144Hz / 300Hz / 1000Hz).
        out.angularDeltaRad = Vector3(
            initialVelRadPerSec_.X * durationSec * integralStep,
            initialVelRadPerSec_.Y * durationSec * integralStep,
            0.0f);
        return out;
    }

    FastPrng prng_{};
    bool active_ = false;
    TailProfile profile_ = TailProfile::None;
    bool hasObservedVel_ = false;
    Vector3 trackedAngularVelRadPerSec_{};
    Vector3 initialVelRadPerSec_{};
    float tailDirPitch_ = 0.0f;
    float tailDirYaw_ = 0.0f;

    uint64_t startMs_ = 0;
    uint64_t lastStepMs_ = 0;
    float fenceMs_ = 0.0f;
    float sampledDurationMs_ = 0.0f;
    float sampledTauMs_ = 55.0f;
    float effectiveAlpha_ = 1.0f;
    float prevHermiteU_ = 0.0f;

    uint64_t shotTimeMs_ = 0;
    uint64_t firedTargetKey_ = 0;
    uint64_t firedTargetGen_ = 0;
    bool upgradedFromPostFire_ = false;

    uint64_t lastPacketTsUs_ = 0;
    uint64_t lastQuietDecayUs_ = 0;
    uint64_t syntheticClockUs_ = 0;
    float pendingMicroCountAccumPitchRad_ = 0.0f;
    float pendingMicroCountAccumYawRad_ = 0.0f;
    uint64_t pendingMicroBucketStartUs_ = 0;
    bool pendingMicroHasAccum_ = false;

    std::array<VelHistoryEntry, kVelHistoryCapacity> velHistory_{};
    std::size_t velHistoryHead_ = 0;
    std::size_t velHistoryCount_ = 0;

    // Lock-free SPSC ring buffer for 1kHz MicroTickOutputPacer emitted packets.
    alignas(64) std::atomic<std::size_t> spscHead_{ 0u };
    alignas(64) std::atomic<std::size_t> spscTail_{ 0u };
    std::atomic<uint64_t> spscDroppedCount_{ 0u };
    std::array<MicroTickPacket, kMicroTickSpscCapacity> spscRing_{};
};

using PostKillInertiaController = KinematicTailController;

}  // namespace OW::Tactical
