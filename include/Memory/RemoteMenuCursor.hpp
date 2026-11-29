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

    namespace Detail {
        inline std::mutex g_mutex;
        inline std::mutex g_threadMutex;
        inline std::thread g_learnThread;
        inline std::atomic<bool> g_stopLearn{ false };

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

        inline bool ReadKernelBytes(uint64_t address, void* dst, size_t size) {
            auto session = mem.AcquireSession();
            V2::Memory::DmaAdmissionController::ScopedContext scope(V2::Memory::DmaReadClass::Control);
            auto admission = mem.AcquireAdmission();
            if (!session || !admission || !mem.vHandle || !address || !dst || size == 0)
                return false;

            const DWORD readPid = KeyState::EffectiveReadPid(
                static_cast<DWORD>(KeyState::keyStateReadPid.load(std::memory_order_acquire)),
                KeyState::keyStateReadUsesKernelMemory.load(std::memory_order_acquire));

            DWORD actual = 0;
            return VMMDLL_MemReadEx(
                mem.vHandle,
                readPid,
                address,
                static_cast<PBYTE>(dst),
                static_cast<DWORD>(size),
                &actual,
                VMMDLL_FLAG_NOCACHE | VMMDLL_FLAG_NOPAGING) != FALSE && actual == size;
        }

        // Reads a potentially sparse kernel region in 64 KB chunks; unreadable chunks are zeroed and flagged.
        inline size_t ReadKernelWindow(uint64_t base, size_t size, std::vector<uint8_t>& outBuf, std::vector<uint8_t>& validChunks) {
            constexpr size_t kChunk = 0x10000;
            const size_t chunkCount = (size + kChunk - 1) / kChunk;
            outBuf.assign(size, 0);
            validChunks.assign(chunkCount, 0);

            auto session = mem.AcquireSession();
            V2::Memory::DmaAdmissionController::ScopedContext scope(V2::Memory::DmaReadClass::Control);
            auto admission = mem.AcquireAdmission();
            if (!session || !admission || !mem.vHandle)
                return 0;

            const DWORD readPid = KeyState::EffectiveReadPid(
                static_cast<DWORD>(KeyState::keyStateReadPid.load(std::memory_order_acquire)),
                KeyState::keyStateReadUsesKernelMemory.load(std::memory_order_acquire));

            size_t okChunks = 0;
            for (size_t c = 0; c < chunkCount; ++c) {
                if (g_stopLearn.load(std::memory_order_acquire))
                    break;
                const size_t off = c * kChunk;
                const size_t len = (std::min)(kChunk, size - off);
                DWORD actual = 0;
                if (VMMDLL_MemReadEx(
                        mem.vHandle,
                        readPid,
                        base + off,
                        outBuf.data() + off,
                        static_cast<DWORD>(len),
                        &actual,
                        VMMDLL_FLAG_NOCACHE | VMMDLL_FLAG_NOPAGING) != FALSE && actual == len) {
                    validChunks[c] = 1;
                    ++okChunks;
                }
            }
            return okChunks;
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

                    constexpr size_t kChunk = 0x10000;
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
                        if (!ReadKernelBytes(c.va, pt, sizeof(pt)) || !InBounds(pt[0], pt[1], w, h)) {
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
        std::lock_guard<std::mutex> lock(Detail::g_mutex);
        Detail::g_cursorAddress = 0;
        Detail::g_boundGafAddress = 0;
        Detail::g_lastRestoreAttemptMs = 0;
        if (Detail::g_state == State::Locked)
            Detail::g_state = State::Idle;
    }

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
        if (!Detail::ReadKernelBytes(candidateVa, pt, sizeof(pt)) || !Detail::InBounds(pt[0], pt[1], w, h))
            return false;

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
        Diagnostics::Info("[REMOTE-CURSOR] Restored va=0x%llX delta=%lld host=%dx%d pos=(%d,%d)",
            static_cast<unsigned long long>(candidateVa),
            static_cast<long long>(savedDelta), w, h, pt[0], pt[1]);
        return true;
    }

    inline bool SampleCursor(int& outX, int& outY) {
        if (!KeyState::IsDmaKeyStateReady())
            return false;
        uint64_t va = 0;
        int w = 1920, h = 1080;
        {
            std::lock_guard<std::mutex> lock(Detail::g_mutex);
            if (Detail::g_state != State::Locked || Detail::g_cursorAddress == 0)
                return false;
            const uint64_t gafAddr = KeyState::gafAsyncKeyStateAddr.load(std::memory_order_acquire);
            if (gafAddr != Detail::g_boundGafAddress) {
                Detail::g_state = State::Idle;
                Detail::g_cursorAddress = 0;
                return false;
            }
            va = Detail::g_cursorAddress;
            w = Detail::g_hostWidth;
            h = Detail::g_hostHeight;
        }
        int32_t pt[2]{};
        if (!Detail::ReadKernelBytes(va, pt, sizeof(pt)))
            return false;
        outX = std::clamp(static_cast<int>(pt[0]), 0, w);
        outY = std::clamp(static_cast<int>(pt[1]), 0, h);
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
