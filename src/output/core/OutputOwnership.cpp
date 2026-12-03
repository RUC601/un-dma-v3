#include "output/OutputOwnership.hpp"

#include <algorithm>
#include <chrono>
#include <tuple>

namespace OW
{
    bool OutputControl::operator<(const OutputControl& other) const noexcept
    {
        return std::tie(kind, code) < std::tie(other.kind, other.code);
    }

    bool OwnerToken::operator<(const OwnerToken& other) const noexcept
    {
        return std::tie(source, id, backendGeneration) <
            std::tie(other.source, other.id, other.backendGeneration);
    }

    OutputOwnership::OutputOwnership(std::uint64_t backendGeneration) noexcept
        : backendGeneration_(backendGeneration)
    {
    }

    std::uint64_t OutputOwnership::BackendGeneration() const noexcept
    {
        return backendGeneration_;
    }

    bool OutputOwnership::TrySetBackendGeneration(
        std::uint64_t backendGeneration) noexcept
    {
        if (!owners_.empty())
            return false;

        backendGeneration_ = backendGeneration;
        return true;
    }

    std::optional<OutputTransition> OutputOwnership::Acquire(
        const OutputControl& control,
        const OwnerToken& owner)
    {
        if (!IsValidControl(control) || !IsValidOwner(owner))
            return std::nullopt;

        auto& owners = owners_[control];
        const bool wasEmpty = owners.empty();
        const auto [unused, inserted] = owners.insert(owner);
        (void)unused;

        if (!inserted)
            return OutputTransition::None;
        return wasEmpty ? OutputTransition::Press : OutputTransition::None;
    }

    std::optional<OutputTransition> OutputOwnership::Release(
        const OutputControl& control,
        const OwnerToken& owner)
    {
        if (!IsValidControl(control) || !IsValidOwner(owner))
            return std::nullopt;

        const auto controlIt = owners_.find(control);
        if (controlIt == owners_.end())
            return OutputTransition::None;

        auto& owners = controlIt->second;
        if (owners.erase(owner) == 0)
            return OutputTransition::None;
        if (!owners.empty())
            return OutputTransition::None;

        owners_.erase(controlIt);
        return OutputTransition::Release;
    }

    std::optional<std::vector<OutputChange>> OutputOwnership::CancelOwner(
        const OwnerToken& owner)
    {
        if (!IsValidOwner(owner))
            return std::nullopt;

        std::vector<OutputChange> changes;
        for (auto controlIt = owners_.begin(); controlIt != owners_.end();) {
            auto& owners = controlIt->second;
            if (owners.erase(owner) == 0 || !owners.empty()) {
                ++controlIt;
                continue;
            }

            changes.push_back({ controlIt->first, OutputTransition::Release });
            controlIt = owners_.erase(controlIt);
        }
        return changes;
    }

    std::vector<OutputChange> OutputOwnership::CancelAll()
    {
        std::vector<OutputChange> changes;
        changes.reserve(owners_.size());
        for (const auto& [control, owners] : owners_) {
            if (!owners.empty())
                changes.push_back({ control, OutputTransition::Release });
        }
        owners_.clear();
        return changes;
    }

    bool OutputOwnership::IsHeld(const OutputControl& control) const
    {
        const auto it = owners_.find(control);
        return it != owners_.end() && !it->second.empty();
    }

    std::size_t OutputOwnership::OwnerCount(const OutputControl& control) const
    {
        const auto it = owners_.find(control);
        return it == owners_.end() ? 0 : it->second.size();
    }

    std::size_t OutputOwnership::HeldControlCount() const noexcept
    {
        return owners_.size();
    }

    bool OutputOwnership::Empty() const noexcept
    {
        return owners_.empty();
    }

    std::vector<OutputControl> OutputOwnership::HeldControls() const
    {
        std::vector<OutputControl> controls;
        controls.reserve(owners_.size());
        for (const auto& [control, owners] : owners_) {
            if (!owners.empty())
                controls.push_back(control);
        }
        return controls;
    }

    bool OutputOwnership::IsValidControl(
        const OutputControl& control) const noexcept
    {
        switch (control.kind) {
        case OutputControlKind::MouseButton:
            return control.code <= 4;
        case OutputControlKind::KeyboardUsage:
            return control.code >= 0x04 && control.code <= 0xDF;
        case OutputControlKind::KeyboardModifier:
            return control.code >= 0xE0 && control.code <= 0xE7;
        default:
            return false;
        }
    }

    bool OutputOwnership::IsValidOwner(const OwnerToken& owner) const noexcept
    {
        if (owner.id == 0 || owner.backendGeneration != backendGeneration_)
            return false;

        switch (owner.source) {
        case OutputOwnerSource::HeroTimedAction:
        case OutputOwnerSource::ZaryaPulse:
        case OutputOwnerSource::GlobalAim:
        case OutputOwnerSource::Trigger:
        case OutputOwnerSource::Sequence:
        case OutputOwnerSource::Viewpoint:
        case OutputOwnerSource::GenjiCombo:
        case OutputOwnerSource::GameAction:
        case OutputOwnerSource::Test:
            return true;
        default:
            return false;
        }
    }

    namespace
    {
        bool IsExclusiveMouseOwner(MouseMoveOwner owner) noexcept
        {
            const auto idx = static_cast<std::size_t>(owner);
            return idx >= static_cast<std::size_t>(MouseMoveOwner::HeroSkill) &&
                idx < MouseMoveOwnershipArbiter::kOwnerCount;
        }
    }

    std::uint64_t MouseMoveOwnershipArbiter::MonotonicNowUs() noexcept
    {
        const auto now = std::chrono::steady_clock::now().time_since_epoch();
        return static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(now).count());
    }

    void MouseMoveOwnershipArbiter::RecomputeActiveExclusiveOwnerLocked() noexcept
    {
        MouseMoveOwner highest = MouseMoveOwner::None;
        for (std::size_t idx = kOwnerCount; idx-- > static_cast<std::size_t>(MouseMoveOwner::HeroSkill);) {
            if (ownerCounts_[idx].load(std::memory_order_relaxed) > 0) {
                highest = static_cast<MouseMoveOwner>(idx);
                break;
            }
        }
        activeExclusiveOwner_.store(
            static_cast<std::uint8_t>(highest),
            std::memory_order_release);
    }

    std::uint64_t MouseMoveOwnershipArbiter::Acquire(
        MouseMoveOwner owner,
        std::uint64_t trailingSoftMuteHoldUs) noexcept
    {
        if (!IsExclusiveMouseOwner(owner))
            return 0;

        std::lock_guard<std::mutex> lock(mutex_);
        const std::uint64_t token = nextToken_++;
        if (nextToken_ == 0)
            nextToken_ = 1;
        activeLeases_.push_back(ActiveLease{ token, owner, trailingSoftMuteHoldUs });
        const auto idx = static_cast<std::size_t>(owner);
        ownerCounts_[idx].fetch_add(1, std::memory_order_acq_rel);
        activeExclusiveCount_.fetch_add(1, std::memory_order_acq_rel);
        RecomputeActiveExclusiveOwnerLocked();
        if (trailingSoftMuteHoldUs > 0) {
            const std::uint64_t target = MonotonicNowUs() + trailingSoftMuteHoldUs;
            std::uint64_t prev = softMuteHoldUntilUs_.load(std::memory_order_relaxed);
            while (prev < target &&
                   !softMuteHoldUntilUs_.compare_exchange_weak(
                       prev, target, std::memory_order_release, std::memory_order_relaxed)) {
            }
        }
        return token;
    }

    void MouseMoveOwnershipArbiter::Release(std::uint64_t token) noexcept
    {
        if (token == 0)
            return;

        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = std::find_if(
            activeLeases_.begin(),
            activeLeases_.end(),
            [token](const ActiveLease& lease) { return lease.token == token; });
        if (it == activeLeases_.end())
            return;

        const MouseMoveOwner owner = it->owner;
        const std::uint64_t trailingHoldUs = it->trailingHoldUs;
        activeLeases_.erase(it);

        const auto idx = static_cast<std::size_t>(owner);
        if (ownerCounts_[idx].load(std::memory_order_relaxed) > 0)
            ownerCounts_[idx].fetch_sub(1, std::memory_order_acq_rel);
        if (activeExclusiveCount_.load(std::memory_order_relaxed) > 0)
            activeExclusiveCount_.fetch_sub(1, std::memory_order_acq_rel);
        RecomputeActiveExclusiveOwnerLocked();

        if (trailingHoldUs > 0) {
            const std::uint64_t target = MonotonicNowUs() + trailingHoldUs;
            std::uint64_t prev = softMuteHoldUntilUs_.load(std::memory_order_relaxed);
            while (prev < target &&
                   !softMuteHoldUntilUs_.compare_exchange_weak(
                       prev, target, std::memory_order_release, std::memory_order_relaxed)) {
            }
        }
    }

    void MouseMoveOwnershipArbiter::ExtendSoftMuteHoldUs(std::uint64_t holdDurationUs) noexcept
    {
        if (holdDurationUs == 0)
            return;
        const std::uint64_t target = MonotonicNowUs() + holdDurationUs;
        std::uint64_t prev = softMuteHoldUntilUs_.load(std::memory_order_relaxed);
        while (prev < target &&
               !softMuteHoldUntilUs_.compare_exchange_weak(
                   prev, target, std::memory_order_release, std::memory_order_relaxed)) {
        }
    }

    void MouseMoveOwnershipArbiter::ClearSoftMuteHold() noexcept
    {
        softMuteHoldUntilUs_.store(0, std::memory_order_release);
    }

    bool MouseMoveOwnershipArbiter::IsPacerSoftMuted() const noexcept
    {
        if (activeExclusiveCount_.load(std::memory_order_acquire) > 0)
            return true;
        const std::uint64_t holdUntil = softMuteHoldUntilUs_.load(std::memory_order_acquire);
        if (holdUntil == 0)
            return false;
        return MonotonicNowUs() < holdUntil;
    }

    bool MouseMoveOwnershipArbiter::AllowsMove(MouseMoveOwner owner) const noexcept
    {
        if (owner == MouseMoveOwner::None)
            return false;
        if (owner == MouseMoveOwner::AimPacer1kHz)
            return !IsPacerSoftMuted();

        const auto idx = static_cast<std::size_t>(owner);
        if (idx >= kOwnerCount)
            return false;
        const std::uint32_t total = activeExclusiveCount_.load(std::memory_order_acquire);
        if (total == 0)
            return true;
        const std::uint32_t ownCount = ownerCounts_[idx].load(std::memory_order_acquire);
        if (ownCount == 0)
            return false;
        // Allow if this owner is the highest-priority active exclusive owner.
        return static_cast<std::uint8_t>(owner) >=
            activeExclusiveOwner_.load(std::memory_order_acquire);
    }

    MouseMoveOwner MouseMoveOwnershipArbiter::ActiveExclusiveOwner() const noexcept
    {
        return static_cast<MouseMoveOwner>(
            activeExclusiveOwner_.load(std::memory_order_acquire));
    }

    std::uint32_t MouseMoveOwnershipArbiter::ActiveExclusiveLeaseCount() const noexcept
    {
        return activeExclusiveCount_.load(std::memory_order_acquire);
    }

    void MouseMoveOwnershipArbiter::Reset() noexcept
    {
        std::lock_guard<std::mutex> lock(mutex_);
        activeLeases_.clear();
        for (auto& count : ownerCounts_)
            count.store(0, std::memory_order_release);
        activeExclusiveCount_.store(0, std::memory_order_release);
        activeExclusiveOwner_.store(
            static_cast<std::uint8_t>(MouseMoveOwner::None),
            std::memory_order_release);
        softMuteHoldUntilUs_.store(0, std::memory_order_release);
    }

    MouseMoveOwnershipArbiter& RuntimeMouseMoveOwnership() noexcept
    {
        static MouseMoveOwnershipArbiter arbiter;
        return arbiter;
    }

    ScopedMouseMoveOwnership::ScopedMouseMoveOwnership(
        MouseMoveOwner owner,
        std::uint64_t trailingSoftMuteHoldUs,
        MouseMoveOwnershipArbiter& arbiter) noexcept
        : arbiter_(&arbiter)
        , token_(arbiter.Acquire(owner, trailingSoftMuteHoldUs))
    {
    }

    ScopedMouseMoveOwnership::~ScopedMouseMoveOwnership() noexcept
    {
        Release();
    }

    ScopedMouseMoveOwnership::ScopedMouseMoveOwnership(
        ScopedMouseMoveOwnership&& other) noexcept
        : arbiter_(other.arbiter_)
        , token_(other.token_)
    {
        other.arbiter_ = nullptr;
        other.token_ = 0;
    }

    ScopedMouseMoveOwnership& ScopedMouseMoveOwnership::operator=(
        ScopedMouseMoveOwnership&& other) noexcept
    {
        if (this != &other) {
            Release();
            arbiter_ = other.arbiter_;
            token_ = other.token_;
            other.arbiter_ = nullptr;
            other.token_ = 0;
        }
        return *this;
    }

    void ScopedMouseMoveOwnership::Release() noexcept
    {
        if (arbiter_ && token_ != 0) {
            arbiter_->Release(token_);
            token_ = 0;
        }
    }
}
