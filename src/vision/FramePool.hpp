#pragma once

#include "vision/ContourTypes.hpp"

#include <array>
#include <cstddef>
#include <memory>
#include <mutex>

namespace V2::Vision {

// Fixed-capacity recycling pool for immutable Vision::Frame snapshots.
// Eliminates ~33 MB/frame VirtualAlloc/VirtualFree + TLB shootdown churn at 2560x1440@144Hz:
// when the last consumer releases its shared_ptr<const Frame>, the custom deleter returns the
// owned Frame (with pre-allocated pixels/mask/componentIds buffers intact) to the fixed-size
// freelist with zero heap allocations inside the noexcept deleter.
// Calling DisableAndClear() when the capture worker stops ensures any late-released consumer
// snapshot (e.g., a frozen UI preview) is freed immediately instead of pinning 33 MB while stopped.
class FramePool : public std::enable_shared_from_this<FramePool> {
public:
    static constexpr std::size_t kMaxPooledFrames = 3;

    std::shared_ptr<Frame> Acquire(bool& outRecycled) {
        std::unique_ptr<Frame> raw;
        {
            std::lock_guard lock(mutex_);
            if (freeCount_ > 0) {
                raw = std::move(freeList_[--freeCount_]);
            }
        }
        outRecycled = (raw != nullptr);
        if (!raw) {
            raw = std::make_unique<Frame>();
        }
        std::weak_ptr<FramePool> weakPool = weak_from_this();
        Frame* ptr = raw.release();
        return std::shared_ptr<Frame>(ptr, [weakPool](Frame* returned) noexcept {
            if (!returned) return;
            if (auto pool = weakPool.lock()) {
                std::lock_guard lock(pool->mutex_);
                if (pool->accepting_ && pool->freeCount_ < kMaxPooledFrames) {
                    pool->freeList_[pool->freeCount_++].reset(returned);
                    return;
                }
            }
            delete returned;
        });
    }

    void Enable() noexcept {
        std::lock_guard lock(mutex_);
        accepting_ = true;
    }

    void DisableAndClear() noexcept {
        std::array<std::unique_ptr<Frame>, kMaxPooledFrames> toRelease{};
        std::size_t count = 0;
        {
            std::lock_guard lock(mutex_);
            accepting_ = false;
            count = freeCount_;
            for (std::size_t i = 0; i < count; ++i) {
                toRelease[i] = std::move(freeList_[i]);
            }
            freeCount_ = 0;
        }
        // Destroy released Frame buffers outside the mutex.
    }

    std::size_t PooledCount() const noexcept {
        std::lock_guard lock(mutex_);
        return freeCount_;
    }

private:
    mutable std::mutex mutex_;
    std::array<std::unique_ptr<Frame>, kMaxPooledFrames> freeList_{};
    std::size_t freeCount_ = 0;
    bool accepting_ = true;
};

} // namespace V2::Vision
