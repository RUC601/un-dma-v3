#pragma once

#include <Windows.h>
#include <atomic>

namespace OW::DisplayWakeLock {

namespace detail {
inline std::atomic<bool> active{ false };
inline std::atomic<DWORD> ownerThreadId{ 0 };
} // namespace detail

inline bool IsActive() noexcept
{
    return detail::active.load(std::memory_order_acquire);
}

// Applies or releases thread-scoped Windows display/system sleep inhibition.
// Must be called from the long-lived UI/main thread so SetThreadExecutionState
// tracks the same thread across startup, toggle, and shutdown.
inline bool Apply(bool enabled) noexcept
{
    const DWORD currentTid = GetCurrentThreadId();
    const bool wasActive = detail::active.load(std::memory_order_acquire);
    const DWORD prevTid = detail::ownerThreadId.load(std::memory_order_acquire);

    if (enabled == wasActive && (!enabled || prevTid == currentTid))
        return true;

    const EXECUTION_STATE flags = enabled
        ? (ES_CONTINUOUS | ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED)
        : ES_CONTINUOUS;

    if (SetThreadExecutionState(flags) == 0)
        return false;

    detail::active.store(enabled, std::memory_order_release);
    detail::ownerThreadId.store(enabled ? currentTid : 0, std::memory_order_release);
    return true;
}

inline void Release() noexcept
{
    Apply(false);
}

} // namespace OW::DisplayWakeLock
