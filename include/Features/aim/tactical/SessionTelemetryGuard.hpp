#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace OW::Tactical {

struct SessionTuningSnapshot {
    float smooth = 0.0f;
    float fovDeg = 0.0f;
    float hitboxScale = 100.0f;
    float reactionMeanMs = 155.0f;
    uint64_t heroId = 0;
};

struct SessionTelemetryGuardStatus {
    bool enabled = true;
    uint32_t reactionSamples = 0;
    uint32_t lockSamples = 0;
    uint32_t shotSamples = 0;
    float rollingReactionMeanMs = 0.0f;
    float rollingLockToHeadMs = 0.0f;
    float rollingHeadshotRatio = 0.0f;

    bool abruptTuningJumpFlagged = false;
    float maxObservedTuningJumpFraction = 0.0f;
    const char* flaggedParameter = "none";
};

// Tracks rolling session timing/headshot baselines and flags abrupt >+/-5% tuning jumps
// within a session without blocking user input. Zero heap allocations.
class SessionTelemetryGuard {
public:
    static constexpr size_t kRollingWindow = 32;
    static constexpr float kAbruptTuningJumpThreshold = 0.05f;  // +/- 5%

    void Reset() noexcept {
        reactionCount_ = 0;
        reactionWrite_ = 0;
        lockCount_ = 0;
        lockWrite_ = 0;
        shotCount_ = 0;
        shotWrite_ = 0;
        hasTuningBaseline_ = false;
        tuningBaseline_ = {};
        abruptJumpFlagged_ = false;
        maxJumpFraction_ = 0.0f;
        flaggedParam_ = "none";
    }

    void SetEnabled(bool enabled) noexcept { enabled_ = enabled; }
    bool Enabled() const noexcept { return enabled_; }

    void RecordReactionMs(float reactionMs) noexcept {
        if (!enabled_ || !std::isfinite(reactionMs) || reactionMs < 0.0f) return;
        reactionRing_[reactionWrite_] = reactionMs;
        reactionWrite_ = (reactionWrite_ + 1) % kRollingWindow;
        if (reactionCount_ < kRollingWindow) ++reactionCount_;
    }

    void RecordLockToHeadMs(float lockToHeadMs) noexcept {
        if (!enabled_ || !std::isfinite(lockToHeadMs) || lockToHeadMs < 0.0f) return;
        lockRing_[lockWrite_] = lockToHeadMs;
        lockWrite_ = (lockWrite_ + 1) % kRollingWindow;
        if (lockCount_ < kRollingWindow) ++lockCount_;
    }

    void RecordShot(bool wasHeadshot) noexcept {
        if (!enabled_) return;
        shotRing_[shotWrite_] = wasHeadshot ? 1u : 0u;
        shotWrite_ = (shotWrite_ + 1) % kRollingWindow;
        if (shotCount_ < kRollingWindow) ++shotCount_;
    }

    // Observes current tuning parameters and returns true if any parameter jumped > +/-5%
    // relative to the session baseline for the same hero. Legitimate hero swaps re-anchor
    // cleanly without raising a false-positive abrupt-jump flag.
    bool ObserveTuning(const SessionTuningSnapshot& snap) noexcept {
        if (!enabled_) return false;
        if (!hasTuningBaseline_) {
            tuningBaseline_ = snap;
            hasTuningBaseline_ = true;
            return false;
        }
        if (snap.heroId != 0 && snap.heroId != tuningBaseline_.heroId) {
            // Transitioning from lobby (heroId == 0) into a match or swapping heroes loads
            // an independent hero preset; re-anchor baseline cleanly without false-positive jumps.
            tuningBaseline_ = snap;
            return abruptJumpFlagged_;
        }

        auto checkParam = [&](float base, float curr, const char* name) noexcept {
            if (!std::isfinite(base) || !std::isfinite(curr) || std::fabs(base) < 1e-4f) {
                return;
            }
            const float relJump = std::fabs(curr - base) / std::fabs(base);
            if (relJump > maxJumpFraction_) {
                maxJumpFraction_ = relJump;
            }
            if (relJump > kAbruptTuningJumpThreshold) {
                abruptJumpFlagged_ = true;
                flaggedParam_ = name;
            }
        };

        checkParam(tuningBaseline_.smooth, snap.smooth, "smooth");
        checkParam(tuningBaseline_.fovDeg, snap.fovDeg, "fov");
        checkParam(tuningBaseline_.hitboxScale, snap.hitboxScale, "hitbox");
        checkParam(tuningBaseline_.reactionMeanMs, snap.reactionMeanMs, "reaction_ms");
        return abruptJumpFlagged_;
    }

    void AcknowledgeTuningBaseline(const SessionTuningSnapshot& snap) noexcept {
        tuningBaseline_ = snap;
        hasTuningBaseline_ = true;
        abruptJumpFlagged_ = false;
        maxJumpFraction_ = 0.0f;
        flaggedParam_ = "none";
    }

    SessionTelemetryGuardStatus Status() const noexcept {
        SessionTelemetryGuardStatus st{};
        st.enabled = enabled_;
        st.reactionSamples = static_cast<uint32_t>(reactionCount_);
        st.lockSamples = static_cast<uint32_t>(lockCount_);
        st.shotSamples = static_cast<uint32_t>(shotCount_);

        if (reactionCount_ > 0) {
            float sum = 0.0f;
            for (size_t i = 0; i < reactionCount_; ++i) sum += reactionRing_[i];
            st.rollingReactionMeanMs = sum / static_cast<float>(reactionCount_);
        }
        if (lockCount_ > 0) {
            float sum = 0.0f;
            for (size_t i = 0; i < lockCount_; ++i) sum += lockRing_[i];
            st.rollingLockToHeadMs = sum / static_cast<float>(lockCount_);
        }
        if (shotCount_ > 0) {
            uint32_t heads = 0;
            for (size_t i = 0; i < shotCount_; ++i) heads += shotRing_[i];
            st.rollingHeadshotRatio = static_cast<float>(heads) / static_cast<float>(shotCount_);
        }

        st.abruptTuningJumpFlagged = abruptJumpFlagged_;
        st.maxObservedTuningJumpFraction = maxJumpFraction_;
        st.flaggedParameter = flaggedParam_;
        return st;
    }

private:
    bool enabled_ = true;
    std::array<float, kRollingWindow> reactionRing_{};
    size_t reactionCount_ = 0;
    size_t reactionWrite_ = 0;

    std::array<float, kRollingWindow> lockRing_{};
    size_t lockCount_ = 0;
    size_t lockWrite_ = 0;

    std::array<uint8_t, kRollingWindow> shotRing_{};
    size_t shotCount_ = 0;
    size_t shotWrite_ = 0;

    bool hasTuningBaseline_ = false;
    SessionTuningSnapshot tuningBaseline_{};
    bool abruptJumpFlagged_ = false;
    float maxJumpFraction_ = 0.0f;
    const char* flaggedParam_ = "none";
};

}  // namespace OW::Tactical
