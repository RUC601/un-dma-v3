#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace OW::SimulationClock {

// Read-only game simulation clock extracted from the level-scoped context:
//   ClientGame      = *(uint64_t*)(base + activeOffsets.clientGameRva)
//   levelContext    = DecodeGameAdmin(*(uint64_t*)(ClientGame + 0x30))
//                     (guarded via vtable == base + activeOffsets.rayContextVtableRva)
//   serverSysMgr    = DecodeServerSystemManager(*(uint64_t*)(levelContext + 0x2E0))
//   interpContext   = serverSysMgr + 0x50 (inline embedded member)
//
// Inside interpContext (128-byte single-page read fused into hotFieldScatter):
//   +0x00 : subtick_us   (uint32_t / int32_t microseconds within tick, or float seconds)
//   +0x10 : current_tick (uint32_t monotonically advancing simulation tick, ~62.5 Hz)
//   +0x78 : base_delay   (float seconds or ms, read-only telemetry only — NEVER added to hitscan lead)
//   +0x7C : cached_ind   (float seconds or ms, read-only telemetry only — NEVER added to hitscan lead)
//
// Strictly read-only. On any pointer, vtable, or plausibility check failure, callers
// fall back seamlessly to local QPC monotonic time (RuntimeTrace::NowUs()).

inline constexpr uint64_t kLevelContextServerSystemManagerOffset = 0x2E0ull;
inline constexpr uint64_t kServerSystemManagerInterpContextOffset = 0x50ull;
inline constexpr size_t   kInterpContextReadSize = 0x80; // 128 bytes (0x00..0x7F)

inline constexpr size_t kOffsetSubtickUs   = 0x00;
inline constexpr size_t kOffsetCurrentTick = 0x10;
inline constexpr size_t kOffsetBaseDelay   = 0x78;
inline constexpr size_t kOffsetCachedInd   = 0x7C;

inline constexpr uint32_t kDefaultTickPeriodUs = 16000u; // 62.5 Hz OW2 simulation tick

enum class Status : uint8_t {
    Inactive = 0,
    PointerUnresolved,
    VtableMismatch,
    ReadFailed,
    ImplausibleData,
    LiveVerified,
};

inline constexpr const char* StatusName(Status status) noexcept {
    switch (status) {
    case Status::Inactive:          return "inactive";
    case Status::PointerUnresolved: return "pointer_unresolved";
    case Status::VtableMismatch:    return "vtable_mismatch";
    case Status::ReadFailed:        return "read_failed";
    case Status::ImplausibleData:   return "implausible_data";
    case Status::LiveVerified:      return "live_verified";
    default:                        return "unknown";
    }
}

struct RawBlock {
    std::array<uint8_t, kInterpContextReadSize> bytes{};
};

struct ParsedFields {
    uint32_t subtickUs = 0;
    uint32_t currentTick = 0;
    float baseDelayMs = 0.0f;
    float cachedIndMs = 0.0f;
    bool subtickValid = false;
    bool tickValid = false;
    bool baseDelayValid = false;
    bool cachedIndValid = false;
};

struct Snapshot {
    Status status = Status::Inactive;
    bool valid = false;            // True only when pointer chain + monotonic tick plausibility passed
    uint64_t connectionEpoch = 0;
    uint64_t sceneGeneration = 0;
    uint64_t levelContext = 0;
    uint64_t serverSystemManager = 0;
    uint64_t interpContext = 0;

    uint32_t currentTick = 0;
    uint32_t subtickUs = 0;
    float baseDelayMs = 0.0f;      // Telemetry only (never added to hitscan lead)
    float cachedIndMs = 0.0f;      // Telemetry only (never added to hitscan lead)
    float measuredTickHz = 0.0f;
    float estimatedTickPeriodUs = static_cast<float>(kDefaultTickPeriodUs);

    uint64_t lastSampleQpcUs = 0;
    uint64_t lastTickAdvanceQpcUs = 0;
    uint64_t tickAdvanceCount = 0;
    uint64_t readCount = 0;
    uint64_t rejectCount = 0;
};

inline uint32_t ReadU32(const RawBlock& block, size_t offset) noexcept {
    if (offset + sizeof(uint32_t) > block.bytes.size())
        return 0;
    uint32_t v = 0;
    std::memcpy(&v, block.bytes.data() + offset, sizeof(v));
    return v;
}

inline float ReadF32(const RawBlock& block, size_t offset) noexcept {
    if (offset + sizeof(float) > block.bytes.size())
        return 0.0f;
    float v = 0.0f;
    std::memcpy(&v, block.bytes.data() + offset, sizeof(v));
    return v;
}

inline bool TryNormalizeDelayToMs(float rawFloat, uint32_t rawU32, float& outMs) noexcept {
    // Handle uint32 ms (0..500), float seconds (0.0001..0.500), or float ms (0.500..500.0).
    // Check rawU32 <= 500u FIRST: IEEE-754 bit patterns 1..500 are positive subnormal floats
    // (~1.4e-45..7.0e-43) that would otherwise be swallowed as ~0.0f seconds. Every normal
    // positive float32 has rawU32 >= 0x00800000 (8,388,608), so the domains are strictly disjoint.
    if (rawU32 <= 500u) {
        outMs = static_cast<float>(rawU32);
        return true;
    }
    if (std::isfinite(rawFloat) && (rawU32 & 0x80000000u) == 0u) {
        if (rawFloat >= 0.0f && rawFloat <= 0.500f) {
            outMs = rawFloat * 1000.0f;
            return true;
        }
        if (rawFloat > 0.500f && rawFloat <= 500.0f) {
            outMs = rawFloat;
            return true;
        }
    }
    outMs = 0.0f;
    return false;
}

inline ParsedFields ParseRawBlock(const RawBlock& block) noexcept {
    ParsedFields out{};
    const uint32_t rawSubtickU32 = ReadU32(block, kOffsetSubtickUs);
    const float rawSubtickF32 = ReadF32(block, kOffsetSubtickUs);
    const uint32_t rawTick = ReadU32(block, kOffsetCurrentTick);

    // Subtick interpretation:
    // Case A: integer microseconds in [0, 50000] (0..50ms within/around a 16ms tick)
    if (rawSubtickU32 <= 50000u) {
        out.subtickUs = rawSubtickU32;
        out.subtickValid = true;
    } else if (std::isfinite(rawSubtickF32) && rawSubtickF32 >= 0.0f && rawSubtickF32 <= 0.050f) {
        // Case B: float seconds in [0, 0.050]
        out.subtickUs = static_cast<uint32_t>(rawSubtickF32 * 1'000'000.0f + 0.5f);
        out.subtickValid = true;
    }

    // Current tick must be non-zero and not a sentinel/pointer-low-half garbage value.
    // Even after 24h at 62.5Hz, tick count is ~5.4M; allow up to 0x3FFFFFFF (~1 billion ticks).
    if (rawTick > 0u && rawTick < 0x40000000u) {
        out.currentTick = rawTick;
        out.tickValid = true;
    }

    out.baseDelayValid = TryNormalizeDelayToMs(
        ReadF32(block, kOffsetBaseDelay),
        ReadU32(block, kOffsetBaseDelay),
        out.baseDelayMs);
    out.cachedIndValid = TryNormalizeDelayToMs(
        ReadF32(block, kOffsetCachedInd),
        ReadU32(block, kOffsetCachedInd),
        out.cachedIndMs);

    return out;
}

// Stateful tracker owned by the acquisition (entity_thread) loop; zero heap allocations.
class Tracker {
public:
    void Reset(uint64_t epoch = 0, uint64_t scene = 0) noexcept {
        state_ = Snapshot{};
        state_.connectionEpoch = epoch;
        state_.sceneGeneration = scene;
        hasLastTick_ = false;
        lastObservedTick_ = 0;
        lastTickAdvanceUs_ = 0;
        monotonicConfirmations_ = 0;
        nonAdvanceStreak_ = 0;
        outOfBandStepStreak_ = 0;
        tickPeriodEmaUs_ = static_cast<float>(kDefaultTickPeriodUs);
    }

    void SetPointerResolution(Status status,
                              uint64_t epoch,
                              uint64_t scene,
                              uint64_t levelContext,
                              uint64_t serverSysMgr,
                              uint64_t interpContext) noexcept {
        if (state_.connectionEpoch != epoch ||
            state_.sceneGeneration != scene ||
            state_.interpContext != interpContext) {
            Reset(epoch, scene);
        }
        state_.levelContext = levelContext;
        state_.serverSystemManager = serverSysMgr;
        state_.interpContext = interpContext;
        if (status != Status::LiveVerified) {
            state_.status = status;
            state_.valid = false;
        }
    }

    // Ingests a fused 128-byte scatter read result. Never blocks, zero allocations.
    const Snapshot& IngestSample(const RawBlock& block,
                                 bool readOk,
                                 uint64_t sampleQpcUs) noexcept {
        ++state_.readCount;
        state_.lastSampleQpcUs = sampleQpcUs;

        if (!readOk || state_.interpContext == 0) {
            state_.status = state_.interpContext == 0 ? Status::PointerUnresolved : Status::ReadFailed;
            state_.valid = false;
            ++state_.rejectCount;
            return state_;
        }

        const ParsedFields parsed = ParseRawBlock(block);
        if (!parsed.tickValid) {
            state_.status = Status::ImplausibleData;
            state_.valid = false;
            ++state_.rejectCount;
            return state_;
        }

        state_.subtickUs = parsed.subtickValid ? parsed.subtickUs : 0u;
        state_.baseDelayMs = parsed.baseDelayValid ? parsed.baseDelayMs : 0.0f;
        state_.cachedIndMs = parsed.cachedIndValid ? parsed.cachedIndMs : 0.0f;

        if (!hasLastTick_) {
            hasLastTick_ = true;
            lastObservedTick_ = parsed.currentTick;
            lastTickAdvanceUs_ = sampleQpcUs;
            state_.currentTick = parsed.currentTick;
            state_.lastTickAdvanceQpcUs = sampleQpcUs;
            // Require >= 2 plausible forward tick advances before declaring LiveVerified.
            state_.status = Status::ImplausibleData;
            state_.valid = false;
            return state_;
        }

        if (parsed.currentTick == lastObservedTick_) {
            ++nonAdvanceStreak_;
            // If tick stays frozen for > 300ms (e.g., menu / dead level / wrong offset), fail closed.
            if (sampleQpcUs > lastTickAdvanceUs_ &&
                (sampleQpcUs - lastTickAdvanceUs_) > 300'000ull) {
                state_.status = Status::ImplausibleData;
                state_.valid = false;
                monotonicConfirmations_ = 0;
            }
            return state_;
        }

        // Tick changed: check forward progression (1..16 ticks over reasonable QPC interval).
        const bool forward = parsed.currentTick > lastObservedTick_;
        const uint32_t tickDelta = forward ? (parsed.currentTick - lastObservedTick_) : 0u;
        const uint64_t qpcDeltaUs = sampleQpcUs > lastTickAdvanceUs_
            ? (sampleQpcUs - lastTickAdvanceUs_)
            : 0ull;

        const bool plausibleStep =
            forward &&
            tickDelta >= 1u && tickDelta <= 16u &&
            qpcDeltaUs >= 500ull && qpcDeltaUs <= 500'000ull;

        lastObservedTick_ = parsed.currentTick;
        state_.currentTick = parsed.currentTick;
        nonAdvanceStreak_ = 0;

        if (!plausibleStep) {
            // Reset confirmation streak on jump/wrap/level-reset without poisoning EMA.
            lastTickAdvanceUs_ = sampleQpcUs;
            state_.lastTickAdvanceQpcUs = sampleQpcUs;
            monotonicConfirmations_ = 0;
            outOfBandStepStreak_ = 0;
            state_.status = Status::ImplausibleData;
            state_.valid = false;
            ++state_.rejectCount;
            return state_;
        }

        const float perTickUs = static_cast<float>(qpcDeltaUs) / static_cast<float>(tickDelta);
        // OW2 server/client sim tick is ~62.5 Hz (16000 us); accept wide plausible band [6000..40000 us] (25..166 Hz).
        if (perTickUs < 6000.0f || perTickUs > 40000.0f) {
            lastTickAdvanceUs_ = sampleQpcUs;
            state_.lastTickAdvanceQpcUs = sampleQpcUs;
            // Once already LiveVerified, a single DMA frame stall can delay observing tick N
            // so tick N+1 arrives < 6ms later. Tolerate a single jittered forward step without
            // dropping LiveVerified (skip EMA update), and fail closed on >= 2 consecutive
            // out-of-band steps or during initial verification.
            if (state_.valid && monotonicConfirmations_ >= 2u && outOfBandStepStreak_ == 0u) {
                ++outOfBandStepStreak_;
                ++state_.tickAdvanceCount;
                return state_;
            }
            monotonicConfirmations_ = 0;
            outOfBandStepStreak_ = 0;
            state_.status = Status::ImplausibleData;
            state_.valid = false;
            ++state_.rejectCount;
            return state_;
        }

        outOfBandStepStreak_ = 0;
        lastTickAdvanceUs_ = sampleQpcUs;
        state_.lastTickAdvanceQpcUs = sampleQpcUs;
        ++state_.tickAdvanceCount;

        if (monotonicConfirmations_ == 0) {
            tickPeriodEmaUs_ = perTickUs;
        } else {
            tickPeriodEmaUs_ = tickPeriodEmaUs_ * 0.85f + perTickUs * 0.15f;
        }
        if (monotonicConfirmations_ < 1000u)
            ++monotonicConfirmations_;

        state_.estimatedTickPeriodUs = tickPeriodEmaUs_;
        state_.measuredTickHz = tickPeriodEmaUs_ > 1.0f
            ? (1'000'000.0f / tickPeriodEmaUs_)
            : 0.0f;

        if (monotonicConfirmations_ >= 2u) {
            state_.status = Status::LiveVerified;
            state_.valid = true;
        }
        return state_;
    }

    const Snapshot& Current() const noexcept { return state_; }

private:
    Snapshot state_{};
    bool hasLastTick_ = false;
    uint32_t lastObservedTick_ = 0;
    uint64_t lastTickAdvanceUs_ = 0;
    uint32_t monotonicConfirmations_ = 0;
    uint32_t nonAdvanceStreak_ = 0;
    uint32_t outOfBandStepStreak_ = 0;
    float tickPeriodEmaUs_ = static_cast<float>(kDefaultTickPeriodUs);
};

// Lock-free, C++20 data-race-free atomic-word seqlock storage for cross-thread
// zero-contention snapshot reads (written by entity_thread at 300 Hz; read by
// aimbot_thread, UI, and TestServer). Storing payload bytes in relaxed atomic
// 64-bit words eliminates strict C++20 abstract-machine UB (and TSan races)
// while keeping zero heap allocations and wait-free single-writer publishing.
class PublishedClock {
public:
    static_assert(std::is_trivially_copyable_v<Snapshot>,
        "SimulationClock::Snapshot must be trivially copyable for atomic-word seqlock");

    void Publish(const Snapshot& snap) noexcept {
        std::array<uint64_t, kWordCount> buf{};
        std::memcpy(buf.data(), &snap, sizeof(Snapshot));

        const uint64_t seq = seq_.load(std::memory_order_relaxed);
        seq_.store(seq + 1u, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_acq_rel);
        for (size_t i = 0; i < kWordCount; ++i)
            words_[i].store(buf[i], std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);
        seq_.store(seq + 2u, std::memory_order_release);
    }

    Snapshot Read() const noexcept {
        std::array<uint64_t, kWordCount> buf{};
        for (int attempt = 0; attempt < 64; ++attempt) {
            const uint64_t s1 = seq_.load(std::memory_order_acquire);
            if ((s1 & 1u) != 0u)
                continue;
            for (size_t i = 0; i < kWordCount; ++i)
                buf[i] = words_[i].load(std::memory_order_relaxed);
            std::atomic_thread_fence(std::memory_order_acquire);
            const uint64_t s2 = seq_.load(std::memory_order_acquire);
            if (s1 == s2) {
                Snapshot copy{};
                std::memcpy(&copy, buf.data(), sizeof(Snapshot));
                return copy;
            }
        }
        return Snapshot{};
    }

    void Clear() noexcept {
        Publish(Snapshot{});
    }

private:
    static constexpr size_t kWordCount = (sizeof(Snapshot) + sizeof(uint64_t) - 1u) / sizeof(uint64_t);
    std::atomic<uint64_t> seq_{ 0u };
    std::array<std::atomic<uint64_t>, kWordCount> words_{};
};

inline PublishedClock& Global() noexcept {
    static PublishedClock instance;
    return instance;
}

} // namespace OW::SimulationClock
