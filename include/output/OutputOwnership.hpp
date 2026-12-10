#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <vector>

namespace OW
{
    enum class OutputControlKind : std::uint8_t
    {
        MouseButton,
        KeyboardUsage,
        KeyboardModifier
    };

    struct OutputControl
    {
        OutputControlKind kind = OutputControlKind::MouseButton;
        std::uint16_t code = 0;

        bool operator==(const OutputControl&) const = default;
        bool operator<(const OutputControl& other) const noexcept;
    };

    enum class OutputOwnerSource : std::uint8_t
    {
        HeroTimedAction,
        ZaryaPulse,
        GlobalAim,
        Trigger,
        Ghost,
        Sequence,
        Viewpoint,
        GenjiCombo,
        GameAction,
        Test
    };

    struct OwnerToken
    {
        OutputOwnerSource source = OutputOwnerSource::Test;
        std::uint64_t id = 0;
        std::uint64_t backendGeneration = 0;

        bool operator==(const OwnerToken&) const = default;
        bool operator<(const OwnerToken& other) const noexcept;
    };

    enum class OutputTransition : std::uint8_t
    {
        Press,
        Release,
        None
    };

    struct OutputChange
    {
        OutputControl control;
        OutputTransition transition = OutputTransition::None;

        bool operator==(const OutputChange&) const = default;
    };

    class OutputOwnership
    {
    public:
        explicit OutputOwnership(std::uint64_t backendGeneration = 0) noexcept;

        std::uint64_t BackendGeneration() const noexcept;

        // A generation may only change while no output is owned. Callers must
        // CancelAll before switching backend generations.
        bool TrySetBackendGeneration(std::uint64_t backendGeneration) noexcept;

        // nullopt means an invalid control/token or a stale backend generation.
        // OutputTransition::None means the valid operation was idempotent or did
        // not change the aggregate held state.
        std::optional<OutputTransition> Acquire(
            const OutputControl& control,
            const OwnerToken& owner);
        std::optional<OutputTransition> Release(
            const OutputControl& control,
            const OwnerToken& owner);

        // CancelOwner removes only the matching owner's leases. nullopt rejects
        // an invalid/stale token. Returned changes contain only aggregate ups.
        std::optional<std::vector<OutputChange>> CancelOwner(
            const OwnerToken& owner);
        std::vector<OutputChange> CancelAll();

        bool IsHeld(const OutputControl& control) const;
        std::size_t OwnerCount(const OutputControl& control) const;
        std::size_t HeldControlCount() const noexcept;
        bool Empty() const noexcept;
        std::vector<OutputControl> HeldControls() const;

    private:
        using OwnerSet = std::set<OwnerToken>;

        bool IsValidControl(const OutputControl& control) const noexcept;
        bool IsValidOwner(const OwnerToken& owner) const noexcept;

        std::uint64_t backendGeneration_ = 0;
        std::map<OutputControl, OwnerSet> owners_;
    };

    // Mouse-move ownership arbitration between the 1kHz MicroTickOutputPacer and
    // higher-priority exclusive emitters (HeroSkills macros, Trigger macros, Calibration).
    enum class MouseMoveOwner : std::uint8_t
    {
        None = 0,
        AimPacer1kHz = 1,
        HeroSkill = 2,
        TriggerMacro = 3,
        Calibration = 4,
        ManualOverride = 5
    };

    class MouseMoveOwnershipArbiter
    {
    public:
        static constexpr std::size_t kOwnerCount = 6;

        MouseMoveOwnershipArbiter() noexcept = default;
        MouseMoveOwnershipArbiter(const MouseMoveOwnershipArbiter&) = delete;
        MouseMoveOwnershipArbiter& operator=(const MouseMoveOwnershipArbiter&) = delete;

        // Acquires an exclusive mouse-move lease for `owner` (HeroSkill, TriggerMacro, etc.).
        // Returns a non-zero lease token on success (0 if owner is None/AimPacer1kHz).
        // Optional `trailingSoftMuteHoldUs` keeps the 1kHz pacer soft-muted for a short
        // inter-tick bridge window after Release() so multi-tick 300Hz skill macros do not
        // suffer 1kHz pacer interference between frames.
        std::uint64_t Acquire(MouseMoveOwner owner,
                              std::uint64_t trailingSoftMuteHoldUs = 0) noexcept;

        // Releases a lease previously obtained from Acquire(). Safe to call with 0 or twice.
        void Release(std::uint64_t token) noexcept;

        // Extends/refreshes the trailing soft-mute hold deadline (microseconds from now).
        void ExtendSoftMuteHoldUs(std::uint64_t holdDurationUs) noexcept;

        // Immediately clears any trailing soft-mute hold (active leases remain unaffected).
        void ClearSoftMuteHold() noexcept;

        // Lock-free 1kHz hot-path check: true iff `owner` is allowed to emit mouse movement now.
        bool AllowsMove(MouseMoveOwner owner) const noexcept;

        // Lock-free 1kHz hot-path check: true iff an exclusive owner or trailing hold
        // currently soft-mutes the 1kHz pacer.
        bool IsPacerSoftMuted() const noexcept;

        // Returns the highest-priority active exclusive owner, or MouseMoveOwner::None.
        MouseMoveOwner ActiveExclusiveOwner() const noexcept;

        // Number of currently active exclusive leases.
        std::uint32_t ActiveExclusiveLeaseCount() const noexcept;

        // Clears all active leases and trailing hold state (for session reset / tests).
        void Reset() noexcept;

    private:
        static std::uint64_t MonotonicNowUs() noexcept;
        void RecomputeActiveExclusiveOwnerLocked() noexcept;

        struct ActiveLease {
            std::uint64_t token = 0;
            MouseMoveOwner owner = MouseMoveOwner::None;
            std::uint64_t trailingHoldUs = 0;
        };

        mutable std::mutex mutex_;
        std::vector<ActiveLease> activeLeases_;
        std::uint64_t nextToken_ = 1;
        std::array<std::atomic<std::uint32_t>, kOwnerCount> ownerCounts_{};
        std::atomic<std::uint32_t> activeExclusiveCount_{ 0 };
        std::atomic<std::uint8_t> activeExclusiveOwner_{ static_cast<std::uint8_t>(MouseMoveOwner::None) };
        std::atomic<std::uint64_t> softMuteHoldUntilUs_{ 0 };
    };

    MouseMoveOwnershipArbiter& RuntimeMouseMoveOwnership() noexcept;

    class ScopedMouseMoveOwnership
    {
    public:
        explicit ScopedMouseMoveOwnership(
            MouseMoveOwner owner,
            std::uint64_t trailingSoftMuteHoldUs = 0,
            MouseMoveOwnershipArbiter& arbiter = RuntimeMouseMoveOwnership()) noexcept;
        ~ScopedMouseMoveOwnership() noexcept;

        ScopedMouseMoveOwnership(const ScopedMouseMoveOwnership&) = delete;
        ScopedMouseMoveOwnership& operator=(const ScopedMouseMoveOwnership&) = delete;
        ScopedMouseMoveOwnership(ScopedMouseMoveOwnership&& other) noexcept;
        ScopedMouseMoveOwnership& operator=(ScopedMouseMoveOwnership&& other) noexcept;

        bool Active() const noexcept { return token_ != 0; }
        std::uint64_t Token() const noexcept { return token_; }
        void Release() noexcept;

    private:
        MouseMoveOwnershipArbiter* arbiter_ = nullptr;
        std::uint64_t token_ = 0;
    };
}
