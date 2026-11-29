#pragma once

#include "Memory/KeyState.hpp"
#include "Memory/Memory.h"
#include "Utils/Diagnostics.hpp"

#include <Windows.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace RemoteMenuCursor {

    enum class State : uint8_t {
        Idle = 0,
        Learning = 1,
        Locked = 2,
        Failed = 3,
    };

    struct StatusSnapshot {
        State state = State::Idle;
        uint64_t cursorAddress = 0;
        int64_t delta = 0;
        int hostWidth = 1920;
        int hostHeight = 1080;
        size_t candidates = 0;
        int samples = 0;
        std::string detail;
    };

    struct CachedCursorSample {
        bool valid = false;
        int x = 0;
        int y = 0;
        int hostWidth = 1920;
        int hostHeight = 1080;
        uint64_t sampledAtMs = 0;
    };

    namespace Detail {
        inline constexpr size_t kKernelWindowChunkBytes = 0x8000; // 32 KB Cold admission quantum
        inline constexpr uint64_t kCursorSampleMinIntervalMs = 6;
        inline constexpr uint64_t kCursorCacheMaxAgeMs = 250;

        struct LockFreeCursorCache {
            mutable std::mutex writeMutex;
            std::atomic<uint64_t> seq{ 0 };
            std::atomic<int> x{ 0 };
            std::atomic<int> y{ 0 };
            std::atomic<int> hostWidth{ 1920 };
            std::atomic<int> hostHeight{ 1080 };
            std::atomic<uint64_t> sampledAtMs{ 0 };
            std::atomic<uint64_t> boundGafAddr{ 0 };
            std::atomic<bool> valid{ false };

            void Store(bool isValid, int px, int py, int w, int h, uint64_t nowMs, uint64_t gaf) noexcept {
                std::lock_guard<std::mutex> lock(writeMutex);
                const uint64_t s = seq.load(std::memory_order_relaxed);
                seq.store(s + 1, std::memory_order_relaxed);
                std::atomic_thread_fence(std::memory_order_release);
                valid.store(isValid, std::memory_order_relaxed);
                x.store(px, std::memory_order_relaxed);
                y.store(py, std::memory_order_relaxed);
                hostWidth.store(w, std::memory_order_relaxed);
                hostHeight.store(h, std::memory_order_relaxed);
                sampledAtMs.store(nowMs, std::memory_order_relaxed);
                boundGafAddr.store(gaf, std::memory_order_relaxed);
                seq.store(s + 2, std::memory_order_release);
            }

            void Invalidate() noexcept {
                Store(false, 0, 0, 1920, 1080, 0, 0);
            }

            bool Load(CachedCursorSample& out, uint64_t expectedGaf, uint64_t nowMs, uint64_t maxAgeMs = kCursorCacheMaxAgeMs) const noexcept {
                for (int attempt = 0; attempt < 8; ++attempt) {
                    const uint64_t s1 = seq.load(std::memory_order_acquire);
                    if (s1 & 1u)
                        continue;
                    const bool v = valid.load(std::memory_order_relaxed);
                    const int px = x.load(std::memory_order_relaxed);
                    const int py = y.load(std::memory_order_relaxed);
                    const int w = hostWidth.load(std::memory_order_relaxed);
                    const int h = hostHeight.load(std::memory_order_relaxed);
                    const uint64_t ts = sampledAtMs.load(std::memory_order_relaxed);
                    const uint64_t gaf = boundGafAddr.load(std::memory_order_relaxed);
                    std::atomic_thread_fence(std::memory_order_acquire);
                    const uint64_t s2 = seq.load(std::memory_order_relaxed);
                    if (s1 != s2)
                        continue;
                    if (!v || gaf == 0 || gaf != expectedGaf || ts == 0 || nowMs < ts || (nowMs - ts) > maxAgeMs)
                        return false;
                    out.valid = true;
                    out.x = px;
                    out.y = py;
                    out.hostWidth = w;
                    out.hostHeight = h;
                    out.sampledAtMs = ts;
                    return true;
                }
                return false;
            }
        };

        inline std::mutex g_mutex;
        inline std::mutex g_threadMutex;
        inline std::thread g_learnThread;
        inline std::atomic<bool> g_stopLearn{ false };

        inline LockFreeCursorCache g_cachedCursor{};
        inline std::atomic<bool> g_samplingActive{ false };
        inline std::atomic<int64_t> g_restoreRequestedDelta{ 0 };
        inline std::atomic<int> g_restoreRequestedHostW{ 1920 };
        inline std::atomic<int> g_restoreRequestedHostH{ 1080 };
        inline std::atomic<uint64_t> g_lastCursorSampleMs{ 0 };

        inline State g_state = State::Idle;
        inline uint64_t g_cursorAddress = 0;
        inline uint64_t g_boundGafAddress = 0;
        inline int64_t g_delta = 0;
        inline int g_hostWidth = 1920;
        inline int g_hostHeight = 1080;
        inline size_t g_candidates = 0;
        inline int g_samples = 0;
        inline std::string g_detail;
        inline bool g_newlyLocked = false;
        inline uint64_t g_lastRestoreAttemptMs = 0;

        inline bool ReadKernelBytes(
            uint64_t address,
            void* dst,
            size_t size,
            V2::Memory::DmaReadClass readClass = V2::Memory::DmaReadClass::Control) {
            if (!address || !dst || size == 0 || size > kKernelWindowChunkBytes) {
                Diagnostics::RecordDmaRead(false, std::chrono::steady_clock::duration::zero());
                return false;
            }
            auto session = mem.AcquireSession();
            V2::Memory::DmaAdmissionController::ScopedContext scope(readClass);
            auto admission = mem.AcquireAdmission();
            const auto start = std::chrono::steady_clock::now();
            if (!session || !admission || !mem.vHandle) {
                Diagnostics::RecordDmaRead(false, std::chrono::steady_clock::duration::zero());
                return false;
            }

            const DWORD readPid = KeyState::EffectiveReadPid(
                static_cast<DWORD>(KeyState::keyStateReadPid.load(std::memory_order_acquire)),
                KeyState::keyStateReadUsesKernelMemory.load(std::memory_order_acquire));

            DWORD actual = 0;
            const bool ok = VMMDLL_MemReadEx(
                mem.vHandle,
                readPid,
                address,
                static_cast<PBYTE>(dst),
                static_cast<DWORD>(size),
                &actual,
                VMMDLL_FLAG_NOCACHE | VMMDLL_FLAG_NOPAGING) != FALSE && actual == size;
            Diagnostics::RecordDmaRead(ok, std::chrono::steady_clock::now() - start);
            return ok;
        }

        template <typename ChunkReadFn, typename CancelFn>
        inline size_t ReadKernelWindowChunked(
            uint64_t base,
            size_t size,
            std::vector<uint8_t>& outBuf,
            std::vector<uint8_t>& validChunks,
            ChunkReadFn&& readChunk,
            CancelFn&& isCancelled) {
            constexpr size_t kChunk = kKernelWindowChunkBytes;
            const size_t chunkCount = (size + kChunk - 1) / kChunk;
            outBuf.assign(size, 0);
            validChunks.assign(chunkCount, 0);

            size_t okChunks = 0;
            for (size_t c = 0; c < chunkCount; ++c) {
                if (isCancelled())
                    break;
                const size_t off = c * kChunk;
                const size_t len = (std::min)(kChunk, size - off);
                bool aborted = false;
                if (readChunk(base + off, outBuf.data() + off, len, aborted)) {
                    validChunks[c] = 1;
                    ++okChunks;
                }
                if (aborted)
                    break;
            }
            return okChunks;
        }

        // Reads a potentially sparse kernel region in <= 32 KB Cold-admitted chunks;
        // unreadable chunks are zeroed and flagged.
        inline size_t ReadKernelWindow(uint64_t base, size_t size, std::vector<uint8_t>& outBuf, std::vector<uint8_t>& validChunks) {
            const DWORD readPid = KeyState::EffectiveReadPid(
                static_cast<DWORD>(KeyState::keyStateReadPid.load(std::memory_order_acquire)),
                KeyState::keyStateReadUsesKernelMemory.load(std::memory_order_acquire));

            return ReadKernelWindowChunked(
                base,
                size,
                outBuf,
                validChunks,
                [&](uint64_t address, uint8_t* dst, size_t len, bool& aborted) -> bool {
                    auto session = mem.AcquireSession();
                    V2::Memory::DmaAdmissionController::ScopedContext scope(V2::Memory::DmaReadClass::Cold);
                    auto admission = mem.AcquireAdmission();
                    if (!session || !admission || !mem.vHandle) {
                        aborted = true;
                        Diagnostics::RecordDmaRead(false, std::chrono::steady_clock::duration::zero());
                        return false;
                    }
                    DWORD actual = 0;
                    const auto start = std::chrono::steady_clock::now();
                    const bool ok = VMMDLL_MemReadEx(
                        mem.vHandle,
                        readPid,
                        address,
                        dst,
                        static_cast<DWORD>(len),
                        &actual,
                        VMMDLL_FLAG_NOCACHE | VMMDLL_FLAG_NOPAGING) != FALSE && actual == len;
                    Diagnostics::RecordDmaRead(ok, std::chrono::steady_clock::now() - start);
                    return ok;
                },
                []() { return g_stopLearn.load(std::memory_order_acquire); });
        }

        struct Candidate {
            uint64_t va = 0;
            int32_t lastX = 0;
            int32_t lastY = 0;
            int32_t minX = 0;
            int32_t maxX = 0;
            int32_t minY = 0;
            int32_t maxY = 0;
            int32_t lastDirX = 0;
            int32_t lastDirY = 0;
            int revX = 0;
            int revY = 0;
            int moveSamples = 0;
            bool alive = true;
        };

        inline bool InBounds(int32_t x, int32_t y, int w, int h) {
            return x >= 0 && x <= w && y >= 0 && y <= h;
        }

        inline void SetProgress(State st, size_t cands, int samples, const std::string& detail) {
            std::lock_guard<std::mutex> lock(g_mutex);
            g_state = st;
            g_candidates = cands;
            g_samples = samples;
            g_detail = detail;
        }

        inline void LearnWorker(int hostWidth, int hostHeight) {
            Diagnostics::ScopedDmaCallsite callsite(Diagnostics::DmaCallsite::KeyState);
            const uint64_t gafAddr = KeyState::gafAsyncKeyStateAddr.load(std::memory_order_acquire);
            if (!KeyState::IsDmaKeyStateReady() || gafAddr < 0x100000ULL) {
                SetProgress(State::Failed, 0, 0, "DMA KeyState not ready");
                return;
            }

            const int w = std::clamp(hostWidth > 0 ? hostWidth : 1920, 640, 7680);
            const int h = std::clamp(hostHeight > 0 ? hostHeight : 1080, 480, 4320);

            struct WindowSpec {
                uint64_t base;
                size_t size;
            };
            const WindowSpec windows[2] = {
                { (gafAddr - 0x40000ULL) & ~0xFFFULL, 0x80000 },   // 512 KB around gafAsyncKeyState (Win10/Win11 fast window)
                { (gafAddr - 0x100000ULL) & ~0xFFFULL, 0x200000 }, // 2 MB wider session window fallback
            };

            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(14);
            int windowIndex = 0;
            int restarts = 0;

            while (!g_stopLearn.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline) {
                const auto& win = windows[windowIndex];
                std::vector<uint8_t> prevBuf, currBuf;
                std::vector<uint8_t> prevValid, currValid;

                SetProgress(State::Learning, 0, 0, "Move host mouse around screen...");
                const size_t ok0 = ReadKernelWindow(win.base, win.size, prevBuf, prevValid);
                if (g_stopLearn.load(std::memory_order_acquire))
                    return;
                if (ok0 == 0) {
                    if (windowIndex == 0) {
                        windowIndex = 1;
                        continue;
                    }
                    SetProgress(State::Failed, 0, 0, "Unable to read host kernel cursor window");
                    return;
                }

                // Wait for motion seeds by diffing two kernel window snapshots.
                std::vector<Candidate> candidates;
                const auto seedDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(windowIndex == 0 ? 3500 : 5000);
                while (!g_stopLearn.load(std::memory_order_acquire) &&
                       std::chrono::steady_clock::now() < seedDeadline &&
                       std::chrono::steady_clock::now() < deadline) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(45));
                    if (g_stopLearn.load(std::memory_order_acquire))
                        return;
                    const size_t ok1 = ReadKernelWindow(win.base, win.size, currBuf, currValid);
                    if (ok1 == 0) continue;

                    constexpr size_t kChunk = kKernelWindowChunkBytes;
                    const size_t maxOff = win.size >= 8 ? (win.size - 8) : 0;
                    for (size_t off = 0; off <= maxOff; off += 4) {
                        const size_t cIdx = off / kChunk;
                        if (cIdx >= prevValid.size() || !prevValid[cIdx] || !currValid[cIdx])
                            continue;
                        if ((off + 7) / kChunk != cIdx)
                            continue;
                        int32_t x0 = 0, y0 = 0, x1 = 0, y1 = 0;
                        std::memcpy(&x0, prevBuf.data() + off, 4);
                        std::memcpy(&y0, prevBuf.data() + off + 4, 4);
                        std::memcpy(&x1, currBuf.data() + off, 4);
                        std::memcpy(&y1, currBuf.data() + off + 4, 4);
                        if (!InBounds(x0, y0, w, h) || !InBounds(x1, y1, w, h))
                            continue;
                        const int32_t dx = x1 - x0;
                        const int32_t dy = y1 - y0;
                        const int32_t manhattan = std::abs(dx) + std::abs(dy);
                        if (manhattan < 2 || std::abs(dx) > w / 2 || std::abs(dy) > h / 2)
                            continue;

                        Candidate cand{};
                        cand.va = win.base + off;
                        cand.lastX = x1;
                        cand.lastY = y1;
                        cand.minX = (std::min)(x0, x1);
                        cand.maxX = (std::max)(x0, x1);
                        cand.minY = (std::min)(y0, y1);
                        cand.maxY = (std::max)(y0, y1);
                        cand.lastDirX = dx > 0 ? 1 : (dx < 0 ? -1 : 0);
                        cand.lastDirY = dy > 0 ? 1 : (dy < 0 ? -1 : 0);
                        cand.moveSamples = 1;
                        candidates.push_back(cand);
                        if (candidates.size() >= 256)
                            break;
                    }

                    if (!candidates.empty())
                        break;

                    prevBuf.swap(currBuf);
                    prevValid.swap(currValid);
                }

                if (candidates.empty()) {
                    if (windowIndex == 0) {
                        windowIndex = 1;
                        continue;
                    }
                    ++restarts;
                    if (restarts >= 2) {
                        SetProgress(State::Failed, 0, 0, "No moving cursor found; keep moving host mouse and retry");
                        return;
                    }
                    continue;
                }

                // Track surviving candidates closely until one clearly matches real 2D mouse motion.
                int totalSamples = 0;
                int qualifiedWait = 0;
                const int minSpanX = (std::max)(64, w / 10);
                const int minSpanY = (std::max)(64, h / 10);

                while (!g_stopLearn.load(std::memory_order_acquire) &&
                       std::chrono::steady_clock::now() < deadline &&
                       !candidates.empty()) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(25));
                    if (g_stopLearn.load(std::memory_order_acquire))
                        return;
                    ++totalSamples;

                    size_t aliveCount = 0;
                    std::vector<size_t> qualifiedIndices;
                    for (size_t i = 0; i < candidates.size(); ++i) {
                        auto& c = candidates[i];
                        if (!c.alive) continue;
                        int32_t pt[2]{};
                        if (!ReadKernelBytes(c.va, pt, sizeof(pt), V2::Memory::DmaReadClass::Cold) ||
                            !InBounds(pt[0], pt[1], w, h)) {
                            c.alive = false;
                            continue;
                        }
                        const int32_t dx = pt[0] - c.lastX;
                        const int32_t dy = pt[1] - c.lastY;
                        if (dx != 0 || dy != 0) {
                            ++c.moveSamples;
                            if (dx != 0) {
                                const int32_t dirX = dx > 0 ? 1 : -1;
                                if (c.lastDirX != 0 && dirX != c.lastDirX)
                                    ++c.revX;
                                c.lastDirX = dirX;
                            }
                            if (dy != 0) {
                                const int32_t dirY = dy > 0 ? 1 : -1;
                                if (c.lastDirY != 0 && dirY != c.lastDirY)
                                    ++c.revY;
                                c.lastDirY = dirY;
                            }
                            c.lastX = pt[0];
                            c.lastY = pt[1];
                            c.minX = (std::min)(c.minX, pt[0]);
                            c.maxX = (std::max)(c.maxX, pt[0]);
                            c.minY = (std::min)(c.minY, pt[1]);
                            c.maxY = (std::max)(c.maxY, pt[1]);
                        }
                        ++aliveCount;
                        if (c.moveSamples >= 10 && c.revX >= 2 && c.revY >= 2 &&
                            (c.maxX - c.minX) >= minSpanX && (c.maxY - c.minY) >= minSpanY) {
                            qualifiedIndices.push_back(i);
                        }
                    }

                    candidates.erase(
                        std::remove_if(candidates.begin(), candidates.end(),
                                       [](const Candidate& c) { return !c.alive; }),
                        candidates.end());

                    SetProgress(State::Learning, candidates.size(), totalSamples,
                                "Keep moving host mouse across screen...");

                    // Re-check qualified after compaction.
                    qualifiedIndices.clear();
                    for (size_t i = 0; i < candidates.size(); ++i) {
                        const auto& c = candidates[i];
                        if (c.moveSamples >= 10 && c.revX >= 2 && c.revY >= 2 &&
                            (c.maxX - c.minX) >= minSpanX && (c.maxY - c.minY) >= minSpanY) {
                            qualifiedIndices.push_back(i);
                        }
                    }

                    if (!qualifiedIndices.empty()) {
                        ++qualifiedWait;
                        if (candidates.size() == 1 || qualifiedWait >= 15) {
                            size_t bestIdx = qualifiedIndices.front();
                            auto scoreOf = [&](const Candidate& c) -> double {
                                const double span = static_cast<double>(c.maxX - c.minX) + static_cast<double>(c.maxY - c.minY);
                                const double distPenalty = static_cast<double>(std::llabs(static_cast<int64_t>(c.va - gafAddr))) * 1e-4;
                                return span + static_cast<double>(c.moveSamples * 8 + (c.revX + c.revY) * 20) - distPenalty;
                            };
                            double bestScore = scoreOf(candidates[bestIdx]);
                            for (size_t idx : qualifiedIndices) {
                                const double sc = scoreOf(candidates[idx]);
                                if (sc > bestScore) {
                                    bestScore = sc;
                                    bestIdx = idx;
                                }
                            }
                            const Candidate& best = candidates[bestIdx];
                            const int64_t delta = static_cast<int64_t>(best.va - gafAddr);
                            {
                                std::lock_guard<std::mutex> lock(g_mutex);
                                g_state = State::Locked;
                                g_cursorAddress = best.va;
                                g_boundGafAddress = gafAddr;
                                g_delta = delta;
                                g_hostWidth = w;
                                g_hostHeight = h;
                                g_candidates = candidates.size();
                                g_samples = totalSamples;
                                g_newlyLocked = true;
                                g_detail = "Locked";
                            }
                            g_cachedCursor.Store(
                                true,
                                std::clamp(static_cast<int>(best.lastX), 0, w),
                                std::clamp(static_cast<int>(best.lastY), 0, h),
                                w,
                                h,
                                GetTickCount64(),
                                gafAddr);
                            Diagnostics::Info(
                                "[REMOTE-CURSOR] Locked va=0x%llX delta=%lld host=%dx%d samples=%d span=[%d..%d, %d..%d]",
                                static_cast<unsigned long long>(best.va),
                                static_cast<long long>(delta),
                                w, h, totalSamples, best.minX, best.maxX, best.minY, best.maxY);
                            return;
                        }
                    }
                }

                // Candidates emptied: widen or retry once.
                if (windowIndex == 0) {
                    windowIndex = 1;
                } else {
                    ++restarts;
                    if (restarts >= 2) break;
                }
            }

            if (!g_stopLearn.load(std::memory_order_acquire)) {
                SetProgress(State::Failed, 0, 0, "Calibration timed out; move mouse continuously and retry");
            }
        }
    } // namespace Detail

    inline void CancelCalibration() {
        std::lock_guard<std::mutex> tlock(Detail::g_threadMutex);
        Detail::g_stopLearn.store(true, std::memory_order_release);
        if (Detail::g_learnThread.joinable())
            Detail::g_learnThread.join();
        Detail::g_stopLearn.store(false, std::memory_order_release);
        std::lock_guard<std::mutex> lock(Detail::g_mutex);
        if (Detail::g_state == State::Learning) {
            Detail::g_state = Detail::g_cursorAddress ? State::Locked : State::Idle;
            Detail::g_detail.clear();
        }
    }

    inline void StartCalibration(int hostWidth, int hostHeight) {
        CancelCalibration();
        std::lock_guard<std::mutex> tlock(Detail::g_threadMutex);
        Detail::g_stopLearn.store(false, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lock(Detail::g_mutex);
            Detail::g_state = State::Learning;
            Detail::g_candidates = 0;
            Detail::g_samples = 0;
            Detail::g_hostWidth = hostWidth > 0 ? hostWidth : 1920;
            Detail::g_hostHeight = hostHeight > 0 ? hostHeight : 1080;
            Detail::g_detail = "Starting...";
        }
        Detail::g_learnThread = std::thread(Detail::LearnWorker, hostWidth, hostHeight);
    }

    inline void ClearCalibration() {
        CancelCalibration();
        Detail::g_restoreRequestedDelta.store(0, std::memory_order_release);
        Detail::g_cachedCursor.Invalidate();
        std::lock_guard<std::mutex> lock(Detail::g_mutex);
        Detail::g_state = State::Idle;
        Detail::g_cursorAddress = 0;
        Detail::g_boundGafAddress = 0;
        Detail::g_delta = 0;
        Detail::g_candidates = 0;
        Detail::g_samples = 0;
        Detail::g_newlyLocked = false;
        Detail::g_detail.clear();
    }

    inline void OnDmaReset() {
        CancelCalibration();
        Detail::g_cachedCursor.Invalidate();
        Detail::g_lastCursorSampleMs.store(0, std::memory_order_release);
        std::lock_guard<std::mutex> lock(Detail::g_mutex);
        Detail::g_cursorAddress = 0;
        Detail::g_boundGafAddress = 0;
        Detail::g_lastRestoreAttemptMs = 0;
        if (Detail::g_state == State::Locked)
            Detail::g_state = State::Idle;
    }

    // Background-only restore helper; called from HostInputLane (never the render thread).
    inline bool TryRestoreSaved(int64_t savedDelta, int hostWidth, int hostHeight) {
        if (savedDelta == 0 || !KeyState::IsDmaKeyStateReady())
            return false;
        const uint64_t gafAddr = KeyState::gafAsyncKeyStateAddr.load(std::memory_order_acquire);
        if (gafAddr == 0)
            return false;

        {
            std::lock_guard<std::mutex> lock(Detail::g_mutex);
            if (Detail::g_state == State::Learning)
                return false;
            if (Detail::g_state == State::Locked && Detail::g_boundGafAddress == gafAddr &&
                Detail::g_delta == savedDelta && Detail::g_cursorAddress != 0)
                return true;
            const uint64_t now = GetTickCount64();
            if (now - Detail::g_lastRestoreAttemptMs < 1500)
                return false;
            Detail::g_lastRestoreAttemptMs = now;
        }

        const int w = std::clamp(hostWidth > 0 ? hostWidth : 1920, 640, 7680);
        const int h = std::clamp(hostHeight > 0 ? hostHeight : 1080, 480, 4320);
        const uint64_t candidateVa = static_cast<uint64_t>(static_cast<int64_t>(gafAddr) + savedDelta);
        int32_t pt[2]{};
        if (!Detail::ReadKernelBytes(candidateVa, pt, sizeof(pt), V2::Memory::DmaReadClass::Cold) ||
            !Detail::InBounds(pt[0], pt[1], w, h))
            return false;

        {
            std::lock_guard<std::mutex> lock(Detail::g_mutex);
            if (Detail::g_state == State::Learning)
                return false;
            Detail::g_state = State::Locked;
            Detail::g_cursorAddress = candidateVa;
            Detail::g_boundGafAddress = gafAddr;
            Detail::g_delta = savedDelta;
            Detail::g_hostWidth = w;
            Detail::g_hostHeight = h;
            Detail::g_detail = "Restored from saved calibration";
        }
        Detail::g_cachedCursor.Store(
            true,
            std::clamp(static_cast<int>(pt[0]), 0, w),
            std::clamp(static_cast<int>(pt[1]), 0, h),
            w,
            h,
            GetTickCount64(),
            gafAddr);
        Diagnostics::Info("[REMOTE-CURSOR] Restored va=0x%llX delta=%lld host=%dx%d pos=(%d,%d)",
            static_cast<unsigned long long>(candidateVa),
            static_cast<long long>(savedDelta), w, h, pt[0], pt[1]);
        return true;
    }

    namespace Detail {
        inline bool SampleCursorDma(int& outX, int& outY, int& outHostW, int& outHostH, uint64_t& outGafAddr) {
            if (!KeyState::IsDmaKeyStateReady())
                return false;
            uint64_t va = 0;
            int w = 1920, h = 1080;
            uint64_t gafAddr = KeyState::gafAsyncKeyStateAddr.load(std::memory_order_acquire);
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                if (g_state != State::Locked || g_cursorAddress == 0)
                    return false;
                if (gafAddr != g_boundGafAddress) {
                    g_state = State::Idle;
                    g_cursorAddress = 0;
                    return false;
                }
                va = g_cursorAddress;
                w = g_hostWidth;
                h = g_hostHeight;
            }
            int32_t pt[2]{};
            if (!ReadKernelBytes(va, pt, sizeof(pt), V2::Memory::DmaReadClass::Control))
                return false;
            outX = std::clamp(static_cast<int>(pt[0]), 0, w);
            outY = std::clamp(static_cast<int>(pt[1]), 0, h);
            outHostW = w;
            outHostH = h;
            outGafAddr = gafAddr;
            return true;
        }
    } // namespace Detail

    // Executed exclusively by HostInputLane (KeyStateThread) under DmaCallsite::KeyState.
    inline void PollFromHostInputLane() {
        if (!KeyState::IsDmaKeyStateReady()) {
            Detail::g_cachedCursor.Invalidate();
            return;
        }

        const int64_t reqDelta = Detail::g_restoreRequestedDelta.load(std::memory_order_acquire);
        if (reqDelta != 0) {
            const int reqW = Detail::g_restoreRequestedHostW.load(std::memory_order_acquire);
            const int reqH = Detail::g_restoreRequestedHostH.load(std::memory_order_acquire);
            TryRestoreSaved(reqDelta, reqW, reqH);
        }

        if (!Detail::g_samplingActive.load(std::memory_order_acquire))
            return;

        const uint64_t nowMs = GetTickCount64();
        const uint64_t lastMs = Detail::g_lastCursorSampleMs.load(std::memory_order_acquire);
        if (lastMs != 0 && nowMs >= lastMs && (nowMs - lastMs) < Detail::kCursorSampleMinIntervalMs)
            return;
        Detail::g_lastCursorSampleMs.store(nowMs, std::memory_order_release);

        int hx = 0, hy = 0, hw = 1920, hh = 1080;
        uint64_t gafAddr = 0;
        if (Detail::SampleCursorDma(hx, hy, hw, hh, gafAddr)) {
            Detail::g_cachedCursor.Store(true, hx, hy, hw, hh, nowMs, gafAddr);
        } else {
            Detail::g_cachedCursor.Invalidate();
        }
    }

    inline void EnsureBackgroundPollRegistered() noexcept {
        KeyState::RegisterHostInputAuxPoll(&PollFromHostInputLane);
    }

    // Lock-free render-thread API: enqueues saved calibration restore for HostInputLane (0 DMA).
    inline void RequestRestoreSaved(int64_t savedDelta, int hostWidth, int hostHeight) noexcept {
        Detail::g_restoreRequestedHostW.store(hostWidth > 0 ? hostWidth : 1920, std::memory_order_relaxed);
        Detail::g_restoreRequestedHostH.store(hostHeight > 0 ? hostHeight : 1080, std::memory_order_relaxed);
        Detail::g_restoreRequestedDelta.store(savedDelta, std::memory_order_release);
        if (savedDelta != 0)
            EnsureBackgroundPollRegistered();
    }

    // Lock-free render-thread API: signals HostInputLane whether remote cursor sampling is needed (0 DMA).
    inline void SetSamplingActive(bool active) noexcept {
        Detail::g_samplingActive.store(active, std::memory_order_release);
        KeyState::SetRemoteCursorActive(active);
        if (active)
            EnsureBackgroundPollRegistered();
    }

    // Lock-free render-thread API: reads the latest HostInputLane cached cursor sample (0 DMA).
    inline bool ReadCachedCursor(CachedCursorSample& out) noexcept {
        if (!KeyState::IsDmaKeyStateReady())
            return false;
        const uint64_t gafAddr = KeyState::gafAsyncKeyStateAddr.load(std::memory_order_acquire);
        if (gafAddr == 0)
            return false;
        return Detail::g_cachedCursor.Load(out, gafAddr, GetTickCount64());
    }

    // Backwards-compatible lock-free cached cursor accessor (0 DMA).
    inline bool SampleCursor(int& outX, int& outY) noexcept {
        CachedCursorSample sample{};
        if (!ReadCachedCursor(sample))
            return false;
        outX = sample.x;
        outY = sample.y;
        return true;
    }

    inline bool ConsumeNewlyLocked(int64_t& outDelta, int& outHostW, int& outHostH) {
        std::lock_guard<std::mutex> lock(Detail::g_mutex);
        if (!Detail::g_newlyLocked)
            return false;
        Detail::g_newlyLocked = false;
        outDelta = Detail::g_delta;
        outHostW = Detail::g_hostWidth;
        outHostH = Detail::g_hostHeight;
        return true;
    }

    inline StatusSnapshot Snapshot() {
        std::lock_guard<std::mutex> lock(Detail::g_mutex);
        StatusSnapshot s{};
        s.state = Detail::g_state;
        s.cursorAddress = Detail::g_cursorAddress;
        s.delta = Detail::g_delta;
        s.hostWidth = Detail::g_hostWidth;
        s.hostHeight = Detail::g_hostHeight;
        s.candidates = Detail::g_candidates;
        s.samples = Detail::g_samples;
        s.detail = Detail::g_detail;
        return s;
    }

} // namespace RemoteMenuCursor
