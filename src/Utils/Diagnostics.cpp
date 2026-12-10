#include "Utils/Diagnostics.hpp"
#include "Utils/Config.hpp"
#ifdef UNLEASHED_DIAGNOSTICS_DMA_RING_TEST
#include "Utils/DiagnosticsDmaRingTest.hpp"
#endif

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdarg>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <deque>
#include <fstream>
#include <limits>
#include <mutex>
#include <string>
#include <vector>

namespace Diagnostics {
namespace {

} // anonymous namespace

// ---- Callsite tag stack (RAII, thread-local) ----

thread_local DmaCallsite tls_dmaCallsite{ DmaCallsite::Unknown };

ScopedDmaCallsite::ScopedDmaCallsite(DmaCallsite cs) {
    m_previous = tls_dmaCallsite;
    tls_dmaCallsite = cs;
}

ScopedDmaCallsite::~ScopedDmaCallsite() {
    tls_dmaCallsite = m_previous;
}

DmaCallsite ScopedDmaCallsite::Current() {
    return tls_dmaCallsite;
}

namespace {
    thread_local DmaCallsite tls_manualStack[8]{};
    thread_local int tls_manualDepth = 0;
}

void ScopedDmaCallsite::Push(DmaCallsite cs) {
    if (tls_manualDepth < 8) {
        tls_manualStack[tls_manualDepth++] = tls_dmaCallsite;
        tls_dmaCallsite = cs;
    }
}

void ScopedDmaCallsite::Pop() {
    if (tls_manualDepth > 0) {
        tls_dmaCallsite = tls_manualStack[--tls_manualDepth];
    }
}

// ---- Lightweight ring buffer for DMA read samples ----

namespace {

struct DmaSample {
    uint64_t timestampMs;
    uint64_t latencyUs;
    uint32_t threadId;
    DmaCallsite callsite;
    bool success;
};

constexpr size_t kDmaRingCapacity = 8192;
std::atomic<size_t> g_dmaRingWrite{ 0 };
DmaSample g_dmaRing[kDmaRingCapacity]{};
std::mutex g_dmaRingMutex;

#ifdef UNLEASHED_DIAGNOSTICS_DMA_RING_TEST
std::atomic<DmaRingTest::Gate> g_testGate{ DmaRingTest::Gate::None };
std::atomic<bool> g_testEntered{ false }, g_testRelease{ false };
std::atomic<uint64_t> g_testClock{ UINT64_MAX };
void DmaTestPause(DmaRingTest::Gate gate) {
    auto expected = gate;
    if (!g_testGate.compare_exchange_strong(expected, DmaRingTest::Gate::None))
        return;
    g_testEntered.store(true);
    const auto deadline = GetTickCount64() + 5000;
    while (!g_testRelease.load() && GetTickCount64() < deadline)
        SwitchToThread();
}
#endif

uint64_t DmaSampleTick() {
#ifdef UNLEASHED_DIAGNOSTICS_DMA_RING_TEST
    const auto tick = g_testClock.load();
    if (tick != UINT64_MAX)
        return tick;
#endif
    return GetTickCount64();
}

std::atomic<uint64_t> g_renderThreadId{ 0 };
std::atomic<uint64_t> g_frameDmaReads{ 0 };
std::atomic<uint64_t> g_frameDmaFailures{ 0 };
std::atomic<uint64_t> g_frameDmaTotalUs{ 0 };
std::atomic<uint64_t> g_frameDmaMaxUs{ 0 };

constexpr uint64_t kSlowFrameLogIntervalMs = 1000;
uint64_t g_slowFrameLastLogMs = 0;
uint64_t g_slowFrameWindowCount = 0;
double g_slowFrameWindowMaxTotalMs = 0.0;
double g_slowFrameWindowMaxRenderMs = 0.0;
double g_slowFrameWindowMaxPresentMs = 0.0;
uint64_t g_slowFrameWindowMaxRtDmaReads = 0;
uint64_t g_slowFrameWindowMaxRtDmaUs = 0;

} // anonymous namespace

// ---- Atomic helpers ----

void UpdateAtomicMin(std::atomic<uint64_t>& target, uint64_t value)
{
    uint64_t current = target.load(std::memory_order_relaxed);
    while (value < current &&
           !target.compare_exchange_weak(current, value, std::memory_order_relaxed)) {
    }
}

void UpdateAtomicMax(std::atomic<uint64_t>& target, uint64_t value)
{
    uint64_t current = target.load(std::memory_order_relaxed);
    while (value > current &&
           !target.compare_exchange_weak(current, value, std::memory_order_relaxed)) {
    }
}

namespace {

void RecordDmaSample(DmaCallsite callsite, bool success, uint64_t latencyUs) {
    const DmaSample sample{ DmaSampleTick(), latencyUs, GetCurrentThreadId(), callsite, success };
    {
        std::lock_guard<std::mutex> lock(g_dmaRingMutex);
        const size_t cursor = g_dmaRingWrite.load(std::memory_order_relaxed);
        g_dmaRing[cursor % kDmaRingCapacity] = sample;
#ifdef UNLEASHED_DIAGNOSTICS_DMA_RING_TEST
        DmaTestPause(DmaRingTest::Gate::WriterBeforeCommit);
#endif
        // Publish only a complete sample; the same mutex protects slot reuse.
        g_dmaRingWrite.store(cursor + 1, std::memory_order_release);
    }

    const uint64_t renderTid = g_renderThreadId.load(std::memory_order_relaxed);
    if (renderTid != 0) {
        if (GetCurrentThreadId() == static_cast<DWORD>(renderTid)) {
            g_frameDmaReads.fetch_add(1, std::memory_order_relaxed);
            if (!success)
                g_frameDmaFailures.fetch_add(1, std::memory_order_relaxed);
            g_frameDmaTotalUs.fetch_add(latencyUs, std::memory_order_relaxed);
            UpdateAtomicMax(g_frameDmaMaxUs, latencyUs);
        }
    }
}

struct DmaSampleSnapshot {
    size_t begin = 0;
    uint64_t now = 0;
    std::vector<DmaSample> samples;
};

DmaSampleSnapshot CopyDmaSamples(size_t begin, size_t end) {
    DmaSampleSnapshot snapshot;
    // Allocate outside the shared critical section; copy at most 8192 samples.
    snapshot.samples.resize(kDmaRingCapacity);
    size_t count = 0;
    {
        std::lock_guard<std::mutex> lock(g_dmaRingMutex);
#ifdef UNLEASHED_DIAGNOSTICS_DMA_RING_TEST
        DmaTestPause(DmaRingTest::Gate::ReaderBeforeCopy);
#endif
        const size_t committed = g_dmaRingWrite.load(std::memory_order_relaxed);
        const size_t oldest = committed > kDmaRingCapacity ? committed - kDmaRingCapacity : 0;
        snapshot.begin = (std::max)(begin, oldest);
        end = (std::min)(end, committed);
        snapshot.now = DmaSampleTick();
        if (end > snapshot.begin) {
            count = end - snapshot.begin;
            const size_t offset = snapshot.begin % kDmaRingCapacity;
            const size_t first = (std::min)(count, kDmaRingCapacity - offset);
            std::copy_n(g_dmaRing + offset, first, snapshot.samples.begin());
            std::copy_n(g_dmaRing, count - first, snapshot.samples.begin() + first);
        }
    }
    snapshot.samples.resize(count);
#ifdef UNLEASHED_DIAGNOSTICS_DMA_RING_TEST
    DmaTestPause(DmaRingTest::Gate::ReaderAfterCopy);
#endif
    return snapshot;
}

void AccumulateDmaSample(DmaWindowStats& stats, const DmaSample& sample) {
    stats.totalReads++;
    const bool slowRead = sample.latencyUs >= stats.slowThresholdUs;
    if (!sample.success)
        stats.failedReads++;
    if (slowRead) {
        stats.slowReads++;
        if (!sample.success)
            stats.slowFailedReads++;
    }
    if (sample.latencyUs > stats.maxLatencyUs)
        stats.maxLatencyUs = sample.latencyUs;

    const int ci = static_cast<int>(sample.callsite);
    if (ci >= 0 && ci < static_cast<int>(DmaCallsite::Count)) {
        stats.perCallsiteReads[ci]++;
        if (!sample.success)
            stats.perCallsiteFailedReads[ci]++;
        if (sample.latencyUs > stats.perCallsiteMaxUs[ci])
            stats.perCallsiteMaxUs[ci] = sample.latencyUs;
        if (sample.success) {
            if (sample.latencyUs > stats.perCallsiteSuccessMaxUs[ci])
                stats.perCallsiteSuccessMaxUs[ci] = sample.latencyUs;
        } else {
            if (sample.latencyUs > stats.perCallsiteFailedMaxUs[ci])
                stats.perCallsiteFailedMaxUs[ci] = sample.latencyUs;
        }
        if (slowRead) {
            stats.perCallsiteSlowReads[ci]++;
            if (!sample.success)
                stats.perCallsiteSlowFailedReads[ci]++;
        }
    }
}

} // anonymous namespace

namespace {

void ResetFrameDmaCounters() {
    g_frameDmaReads.store(0, std::memory_order_relaxed);
    g_frameDmaFailures.store(0, std::memory_order_relaxed);
    g_frameDmaTotalUs.store(0, std::memory_order_relaxed);
    g_frameDmaMaxUs.store(0, std::memory_order_relaxed);
}

std::atomic<bool> g_initialized{ false };
std::atomic<int> g_minLevel{ static_cast<int>(LogLevel::Info) };

std::mutex g_logMutex;
std::ofstream g_logFile;
std::string g_logPath = "./undma_cn_diag.log";

std::atomic<bool> g_aimLogInitialized{ false };
std::mutex g_aimLogMutex;
std::ofstream g_aimLogFile;
std::string g_aimLogPath = "./undma_cn_aim_diag.log";
uint64_t g_aimLogLastFlushMs = 0;

std::mutex g_ringLogMutex;
std::deque<std::string> g_ringLogLines;
size_t g_ringLogCapacity = DefaultLogLineCapacity;
std::atomic<bool> g_logOverlayVisible{ false };

std::atomic<uint64_t> g_dmaReadSucceeded{ 0 };
std::atomic<uint64_t> g_dmaReadFailed{ 0 };
std::atomic<uint64_t> g_dmaReadLatencyTotalUs{ 0 };
std::atomic<uint64_t> g_dmaReadLatencyMinUs{ (std::numeric_limits<uint64_t>::max)() };
std::atomic<uint64_t> g_dmaReadLatencyMaxUs{ 0 };

std::atomic<uint64_t> g_decryptFailures{ 0 };
std::atomic<uint64_t> g_invalidEntities{ 0 };

std::atomic<uint64_t> g_entityCount{ 0 };
std::atomic<uint64_t> g_lastScanEntityCount{ 0 };
std::atomic<uint64_t> g_entityScanCycles{ 0 };
std::atomic<uint64_t> g_entityProcessCycles{ 0 };
std::atomic<uint64_t> g_entityScanHzMilli{ 0 };
std::atomic<uint64_t> g_entityProcessHzMilli{ 0 };
std::atomic<uint64_t> g_viewMatrixPublishCycles{ 0 };
std::atomic<uint64_t> g_viewMatrixPublishHzMilli{ 0 };
std::atomic<uint64_t> g_viewMatrixPublishLastTickMs{ 0 };
std::atomic<uint64_t> g_viewMatrixPublishLastTickUs{ 0 };
std::atomic<uint64_t> g_viewMatrixPublishLastIntervalMs{ 0 };
std::atomic<uint64_t> g_viewMatrixPublishMaxIntervalMs{ 0 };
std::atomic<uint64_t> g_viewMatrixPublishLastIntervalUs{ 0 };
std::atomic<uint64_t> g_viewMatrixPublishMaxIntervalUs{ 0 };
std::atomic<uint64_t> g_viewMatrixPublishRateWindowStartUs{ 0 };
std::atomic<uint64_t> g_viewMatrixPublishRateWindowStartCycles{ 0 };
struct AtomicMetric {
    std::atomic<uint64_t> total{ 0 };
    std::atomic<uint64_t> last{ 0 };
    std::atomic<uint64_t> max{ 0 };
    void Record(uint64_t v) {
        total.fetch_add(v, std::memory_order_relaxed);
        last.store(v, std::memory_order_relaxed);
        UpdateAtomicMax(max, v);
    }
    void Read(double samples, double& outAvg, uint64_t& outLast, uint64_t& outMax) const {
        outLast = last.load(std::memory_order_relaxed);
        outMax = max.load(std::memory_order_relaxed);
        if (samples > 0.0) outAvg = static_cast<double>(total.load(std::memory_order_relaxed)) / samples;
    }
};

struct PresentChannelAtomics {
    std::atomic<uint64_t> cycles{ 0 }, hzMilli{ 0 }, lastTickMs{ 0 }, lastTickUs{ 0 }, lastIntervalMs{ 0 }, maxIntervalMs{ 0 }, lastCount{ 0 };
    std::atomic<uint64_t> srcRaw{ 0 }, srcInterp{ 0 }, srcExtrap{ 0 }, srcHold{ 0 };
    std::atomic<uint64_t> predSamples{ 0 }, predTotalUs{ 0 }, predMaxUs{ 0 };
};

std::atomic<bool> g_processTimerResolutionRequested{ false };
std::atomic<bool> g_processTimerResolutionEnabled{ false };
std::atomic<uint32_t> g_processTimerResolutionResult{ 0 };
std::atomic<uint64_t> g_viewMatrixRequestedPeriodUs{ 0 };
std::atomic<uint64_t> g_viewMatrixConfiguredSpinTailUs{ 0 };
std::atomic<bool> g_viewMatrixAboveNormalRequested{ false };
std::atomic<bool> g_viewMatrixAboveNormalApplied{ false };
std::atomic<uint64_t> g_viewMatrixTimingSamples{ 0 };
std::atomic<uint64_t> g_viewMatrixMissedPeriods{ 0 };
AtomicMetric g_vmActualWaitUs, g_vmSchedulerLatenessUs, g_vmDmaExecuteUs, g_vmCycleIntervalUs, g_vmSampleExecuteUs;
std::atomic<uint64_t> g_renderViewMatrixUseCount{ 0 };
std::atomic<uint64_t> g_renderViewMatrixUseLastAgeMs{ 0 };
std::atomic<uint64_t> g_renderViewMatrixUseMaxAgeMs{ 0 };
std::atomic<uint64_t> g_renderViewMatrixUseMissingPublish{ 0 };
std::atomic<uint64_t> g_renderViewMatrixUseOver16Ms{ 0 };
std::atomic<uint64_t> g_renderViewMatrixUseOver33Ms{ 0 };
std::atomic<uint64_t> g_renderViewMatrixUseOver50Ms{ 0 };
std::atomic<uint64_t> g_entityPublishCycles{ 0 };
std::atomic<uint64_t> g_entityPublishHzMilli{ 0 };
std::atomic<uint64_t> g_entityPublishLastTickMs{ 0 };
std::atomic<uint64_t> g_entityPublishLastIntervalMs{ 0 };
std::atomic<uint64_t> g_entityPublishMaxIntervalMs{ 0 };
std::atomic<uint64_t> g_entityPublishLastCount{ 0 };
PresentChannelAtomics g_entityPresentChannel{};
PresentChannelAtomics g_entityRenderPresentChannel{};
std::atomic<uint64_t> g_entitySnapshotCopyCount{ 0 };
std::atomic<uint64_t> g_entitySnapshotCopyLastCount{ 0 };
std::atomic<uint64_t> g_entitySnapshotCopyLastUs{ 0 };
std::atomic<uint64_t> g_entitySnapshotCopyMaxUs{ 0 };
std::atomic<uint64_t> g_dynamicSnapshotCopyCount{ 0 };
std::atomic<uint64_t> g_dynamicSnapshotCopyLastCount{ 0 };
std::atomic<uint64_t> g_dynamicSnapshotCopyLastUs{ 0 };
std::atomic<uint64_t> g_dynamicSnapshotCopyMaxUs{ 0 };
std::mutex g_snapshotStatsMutex;
RosterStats g_rosterStats{};
EntityProcessStats g_entityProcessStats{};
PlayerInfoStats g_playerInfoStats{};
LocalEntityStats g_localEntityStats{};
ViewMatrixStabilityStats g_viewMatrixStabilityStats{};
uint64_t g_viewMatrixLastRejectTickMs = 0;
ProjectionStabilityStats g_projectionStabilityStats{};
uint64_t g_projectionLastGlobalJumpTickMs = 0;
OverlayCanvasStats g_overlayCanvasStats{};
uint64_t g_overlayCanvasLastBoundsChangeTickMs = 0;
uint64_t g_overlayCanvasLastSwapchainResizeTickMs = 0;
std::atomic<uint64_t> g_sdkComponentKeyCacheHit{ 0 };
std::atomic<uint64_t> g_sdkComponentKeyCacheMiss{ 0 };
std::atomic<uint64_t> g_sdkBeginFrameScan{ 0 };
std::atomic<uint64_t> g_sdkBeginFrameProcess{ 0 };
std::atomic<uint64_t> g_sdkBeginFrameUnknown{ 0 };
std::atomic<uint64_t> g_framesRendered{ 0 };

std::atomic<bool> g_dmaReady{ false };
std::atomic<bool> g_processAttached{ false };
std::atomic<int> g_keyStatus{ static_cast<int>(KeyStatus::Unknown) };
std::atomic<uint64_t> g_globalKey1{ 0 };
std::atomic<uint64_t> g_globalKey2{ 0 };
std::atomic<bool> g_dmaProbeAttempted{ false };
std::atomic<bool> g_dmaProbeSucceeded{ false };
std::atomic<uint64_t> g_dmaProbeAddress{ 0 };
std::atomic<uint32_t> g_dmaProbeMagic{ 0 };
std::atomic<bool> g_viewMatrixResolved{ false };
std::atomic<bool> g_viewMatrixValid{ false };
std::atomic<bool> g_renderDrawRadarCalled{ false };
std::atomic<bool> g_renderPlayerInfoCalled{ false };
std::atomic<bool> g_renderSkillInfoCalled{ false };
std::atomic<bool> g_renderEntityListEmpty{ true };

std::mutex g_entityScanDetailMutex;
EntityScanDetailStats g_entityScanDetail{};
std::mutex g_entityPipelineMutex;
EntityPipelineScanStats g_entityPipelineScan{};
EntityPipelineProcessStats g_entityPipelineProcess{};

std::mutex g_fpsMutex;
std::chrono::steady_clock::time_point g_lastFpsTime = std::chrono::steady_clock::now();
uint64_t g_lastFpsFrameCount = 0;
double g_lastFps = 0.0;

std::atomic<bool> g_renderWorkloadBoxPerfMode{ false };
std::atomic<uint64_t> g_renderWorkloadLinePrimitives{ 0 };
std::atomic<uint64_t> g_renderWorkloadRectPrimitives{ 0 };
std::atomic<uint64_t> g_renderWorkloadFilledRectPrimitives{ 0 };
std::atomic<uint64_t> g_renderWorkloadTextCalls{ 0 };
std::atomic<uint64_t> g_renderWorkloadIconCalls{ 0 };
std::atomic<uint64_t> g_renderWorkloadCornerBoxes{ 0 };
std::atomic<uint64_t> g_renderWorkloadFastBoxes{ 0 };
std::mutex g_renderWorkloadMutex;
RenderWorkloadStats g_lastRenderWorkload{};

bool ShouldLog(LogLevel level)
{
    return static_cast<int>(level) <= g_minLevel.load(std::memory_order_relaxed);
}

std::string BuildTimestamp()
{
    const auto now = std::chrono::system_clock::now();
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        now.time_since_epoch()) % 1000;
    const std::time_t nowTime = std::chrono::system_clock::to_time_t(now);

    std::tm localTime{};
    localtime_s(&localTime, &nowTime);

    char buffer[64] = {};
    std::strftime(buffer, sizeof(buffer), "%Y-%m-%d %H:%M:%S", &localTime);

    char stamped[80] = {};
    std::snprintf(stamped, sizeof(stamped), "%s.%03lld",
        buffer, static_cast<long long>(ms.count()));
    return stamped;
}

void AppendRingLogLine(const char* line)
{
    if (!line || !*line)
        return;

    std::lock_guard<std::mutex> lock(g_ringLogMutex);
    while (g_ringLogLines.size() >= g_ringLogCapacity)
        g_ringLogLines.pop_front();
    g_ringLogLines.emplace_back(line);
}

void LogV(LogLevel level, const char* fmt, va_list args)
{
    if (!ShouldLog(level))
        return;

    std::array<char, 2048> message{};
    std::vsnprintf(message.data(), message.size(), fmt, args);

    char line[2300] = {};
    std::snprintf(line, sizeof(line), "[%s] [%s] %s",
        BuildTimestamp().c_str(), ToString(level), message.data());

    AppendRingLogLine(line);

    std::lock_guard<std::mutex> lock(g_logMutex);
    std::printf("%s\n", line);

    if (g_logFile.is_open()) {
        g_logFile << line << '\n';
        if (level == LogLevel::Error || level == LogLevel::Warn)
            g_logFile.flush();
    }
}

void AimLogV(const char* fmt, va_list args)
{
    std::array<char, 2048> message{};
    std::vsnprintf(message.data(), message.size(), fmt, args);

    char line[2300] = {};
    std::snprintf(line, sizeof(line), "[%s] [AIM] %s",
        BuildTimestamp().c_str(), message.data());

    AppendRingLogLine(line);

    std::lock_guard<std::mutex> lock(g_aimLogMutex);
    if (!g_aimLogInitialized.load(std::memory_order_acquire)) {
        g_aimLogFile.open(g_aimLogPath, std::ios::out | std::ios::app);
        g_aimLogInitialized.store(true, std::memory_order_release);
    }

    if (g_aimLogFile.is_open()) {
        g_aimLogFile << line << '\n';
        const uint64_t nowMs = GetTickCount64();
        if (g_aimLogLastFlushMs == 0 || nowMs - g_aimLogLastFlushMs >= 250) {
            g_aimLogFile.flush();
            g_aimLogLastFlushMs = nowMs;
        }
    }
}

double UpdateFps()
{
    constexpr double kMinFpsSampleSeconds = 0.25;
    const auto now = std::chrono::steady_clock::now();
    const uint64_t frames = g_framesRendered.load(std::memory_order_relaxed);

    std::lock_guard<std::mutex> lock(g_fpsMutex);
    const std::chrono::duration<double> elapsed = now - g_lastFpsTime;
    if (elapsed.count() >= kMinFpsSampleSeconds) {
        const uint64_t deltaFrames = frames - g_lastFpsFrameCount;
        g_lastFps = static_cast<double>(deltaFrames) / elapsed.count();
        g_lastFpsFrameCount = frames;
        g_lastFpsTime = now;
    }
    return g_lastFps;
}

void RecordPublishCadence(std::atomic<uint64_t>& cycles,
                          std::atomic<uint64_t>& hzMilli,
                          std::atomic<uint64_t>& lastTickMs,
                          std::atomic<uint64_t>& lastIntervalMs,
                          std::atomic<uint64_t>& maxIntervalMs,
                          size_t count,
                          std::atomic<uint64_t>* lastCount)
{
    const uint64_t nowMs = GetTickCount64();
    const uint64_t previousMs = lastTickMs.exchange(nowMs, std::memory_order_relaxed);
    cycles.fetch_add(1, std::memory_order_relaxed);
    if (lastCount)
        lastCount->store(static_cast<uint64_t>(count), std::memory_order_relaxed);

    if (previousMs == 0 || nowMs <= previousMs)
        return;

    const uint64_t intervalMs = nowMs - previousMs;
    lastIntervalMs.store(intervalMs, std::memory_order_relaxed);
    UpdateAtomicMax(maxIntervalMs, intervalMs);
    hzMilli.store(intervalMs > 0 ? (1000000ULL / intervalMs) : 0ULL,
                  std::memory_order_relaxed);
}

void RecordHighResPublishCadence(std::atomic<uint64_t>& cycles,
                                  std::atomic<uint64_t>& hzMilli,
                                  std::atomic<uint64_t>& lastTickMs,
                                  std::atomic<uint64_t>& lastTickUs,
                                  std::atomic<uint64_t>& lastIntervalMs,
                                  std::atomic<uint64_t>& maxIntervalMs,
                                  size_t count,
                                  std::atomic<uint64_t>* lastCount)
{
    const uint64_t nowMs = GetTickCount64();
    const uint64_t nowUs = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
    const uint64_t previousUs = lastTickUs.exchange(nowUs, std::memory_order_relaxed);
    lastTickMs.store(nowMs, std::memory_order_relaxed);
    cycles.fetch_add(1, std::memory_order_relaxed);
    if (lastCount)
        lastCount->store(static_cast<uint64_t>(count), std::memory_order_relaxed);

    if (previousUs == 0 || nowUs <= previousUs)
        return;

    const uint64_t intervalUs = nowUs - previousUs;
    const uint64_t intervalMs = (intervalUs + 500ULL) / 1000ULL;
    lastIntervalMs.store(intervalMs, std::memory_order_relaxed);
    UpdateAtomicMax(maxIntervalMs, intervalMs);
    hzMilli.store(intervalUs > 0 ? (1000000000ULL / intervalUs) : 0ULL,
                  std::memory_order_relaxed);
}

void RecordSnapshotCopy(std::atomic<uint64_t>& copies,
                        std::atomic<uint64_t>& lastCount,
                        std::atomic<uint64_t>& lastUs,
                        std::atomic<uint64_t>& maxUs,
                        size_t count,
                        std::chrono::steady_clock::duration elapsed)
{
    const auto measuredUs = std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count();
    const uint64_t elapsedUs = measuredUs > 0 ? static_cast<uint64_t>(measuredUs) : 0ULL;
    copies.fetch_add(1, std::memory_order_relaxed);
    lastCount.store(static_cast<uint64_t>(count), std::memory_order_relaxed);
    lastUs.store(elapsedUs, std::memory_order_relaxed);
    UpdateAtomicMax(maxUs, elapsedUs);
}

PublishCadenceStats BuildPublishStats(const std::atomic<uint64_t>& cycles,
                                      const std::atomic<uint64_t>& hzMilli,
                                      const std::atomic<uint64_t>& lastTickMs,
                                      const std::atomic<uint64_t>& lastIntervalMs,
                                      const std::atomic<uint64_t>& maxIntervalMs,
                                      const std::atomic<uint64_t>* lastCount)
{
    PublishCadenceStats stats{};
    stats.cycles = cycles.load(std::memory_order_relaxed);
    stats.hz = static_cast<double>(hzMilli.load(std::memory_order_relaxed)) / 1000.0;
    const uint64_t lastTick = lastTickMs.load(std::memory_order_relaxed);
    stats.ageMs = lastTick == 0 ? 0 : GetTickCount64() - lastTick;
    stats.lastIntervalMs = lastIntervalMs.load(std::memory_order_relaxed);
    stats.maxIntervalMs = maxIntervalMs.load(std::memory_order_relaxed);
    if (lastCount)
        stats.lastCount = static_cast<size_t>(lastCount->load(std::memory_order_relaxed));
    return stats;
}

PresentPredictionStats BuildPresentPredictionStats(
    const std::atomic<uint64_t>& samples,
    const std::atomic<uint64_t>& totalUs,
    const std::atomic<uint64_t>& maxUs)
{
    PresentPredictionStats stats{};
    stats.samples = samples.load(std::memory_order_relaxed);
    stats.maxMs = static_cast<double>(maxUs.load(std::memory_order_relaxed)) / 1000.0;
    if (stats.samples > 0) {
        stats.avgMs =
            static_cast<double>(totalUs.load(std::memory_order_relaxed)) /
            static_cast<double>(stats.samples) /
            1000.0;
    }
    return stats;
}

SnapshotCopyStats BuildSnapshotCopyStats(const std::atomic<uint64_t>& copies,
                                         const std::atomic<uint64_t>& lastCount,
                                         const std::atomic<uint64_t>& lastUs,
                                         const std::atomic<uint64_t>& maxUs)
{
    SnapshotCopyStats stats{};
    stats.copies = copies.load(std::memory_order_relaxed);
    stats.lastCount = static_cast<size_t>(lastCount.load(std::memory_order_relaxed));
    stats.lastMs = static_cast<double>(lastUs.load(std::memory_order_relaxed)) / 1000.0;
    stats.maxMs = static_cast<double>(maxUs.load(std::memory_order_relaxed)) / 1000.0;
    return stats;
}

DmaReadStats BuildDmaReadStats()
{
    DmaReadStats stats{};
    stats.succeeded = g_dmaReadSucceeded.load(std::memory_order_relaxed);
    stats.failed = g_dmaReadFailed.load(std::memory_order_relaxed);
    stats.total = stats.succeeded + stats.failed;
    stats.maxLatencyUs = g_dmaReadLatencyMaxUs.load(std::memory_order_relaxed);

    const uint64_t minLatency = g_dmaReadLatencyMinUs.load(std::memory_order_relaxed);
    stats.minLatencyUs =
        stats.total == 0 || minLatency == (std::numeric_limits<uint64_t>::max)()
            ? 0
            : minLatency;
    stats.avgLatencyUs =
        stats.total == 0
            ? 0
            : g_dmaReadLatencyTotalUs.load(std::memory_order_relaxed) / stats.total;
    return stats;
}

ViewMatrixConsumerStats BuildViewMatrixConsumerStats()
{
    ViewMatrixConsumerStats stats{};
    stats.uses = g_renderViewMatrixUseCount.load(std::memory_order_relaxed);
    stats.lastAgeMs = g_renderViewMatrixUseLastAgeMs.load(std::memory_order_relaxed);
    stats.maxAgeMs = g_renderViewMatrixUseMaxAgeMs.load(std::memory_order_relaxed);
    stats.missingPublishUses =
        g_renderViewMatrixUseMissingPublish.load(std::memory_order_relaxed);
    stats.over16Ms = g_renderViewMatrixUseOver16Ms.load(std::memory_order_relaxed);
    stats.over33Ms = g_renderViewMatrixUseOver33Ms.load(std::memory_order_relaxed);
    stats.over50Ms = g_renderViewMatrixUseOver50Ms.load(std::memory_order_relaxed);
    return stats;
}

} // namespace

const char* ToString(LogLevel level)
{
    switch (level) {
    case LogLevel::Error: return "ERROR";
    case LogLevel::Warn:  return "WARN";
    case LogLevel::Info:  return "INFO";
    case LogLevel::Debug: return "DEBUG";
    case LogLevel::Trace: return "TRACE";
    default:              return "UNKNOWN";
    }
}

const char* ToString(DmaCallsite cs)
{
    switch (cs) {
    case DmaCallsite::EntityScan:             return "EntityScan";
    case DmaCallsite::EntityScanRoot:         return "EntityScanRoot";
    case DmaCallsite::EntityScanListRead:     return "EntityScanListRead";
    case DmaCallsite::EntityScanRecordBuild:  return "EntityScanRecordBuild";
    case DmaCallsite::EntityScanRecordMatchId:return "EntityScanRecordMatchId";
    case DmaCallsite::EntityScanRecordHeader: return "EntityScanRecordHeader";
    case DmaCallsite::EntityScanRecordPoolPtr:return "EntityScanRecordPoolPtr";
    case DmaCallsite::EntityScanRecordPoolId: return "EntityScanRecordPoolId";
    case DmaCallsite::EntityScanMatchLink:    return "EntityScanMatchLink";
    case DmaCallsite::EntityScanTargetMap:    return "EntityScanTargetMap";
    case DmaCallsite::EntityScanMapCandidate: return "EntityScanMapCandidate";
    case DmaCallsite::EntityScanLinkTargetResolve:
        return "EntityScanLinkTargetResolve";
    case DmaCallsite::EntityScanSelfValidation:
        return "EntityScanSelfValidation";
    case DmaCallsite::EntityScanComponentValidation:
        return "EntityScanComponentValidation";
    case DmaCallsite::EntityDecrypt:          return "EntityDecrypt";
    case DmaCallsite::EntityBaseDecrypt:      return "EntityBaseDecrypt";
    case DmaCallsite::EntityHeaderSpecial:    return "EntityHeaderSpecial";
    case DmaCallsite::EntityHotScatter:       return "EntityHotScatter";
    case DmaCallsite::EntityHotFields:        return "EntityHotFields";
    case DmaCallsite::EntityRotationPosition: return "EntityRotationPosition";
    case DmaCallsite::ViewMatrix:             return "ViewMatrix";
    case DmaCallsite::BoneChain:              return "BoneChain";
    case DmaCallsite::KeyState:               return "KeyState";
    case DmaCallsite::Aimbot:                 return "Aimbot";
    case DmaCallsite::RenderCanvas:           return "RenderCanvas";
    case DmaCallsite::EntityPrefetch:         return "EntityPrefetch";
    default:                                  return "Unknown";
    }
}

const char* ToString(SdkFrameSource source)
{
    switch (source) {
    case SdkFrameSource::Scan:    return "scan";
    case SdkFrameSource::Process: return "process";
    default:                      return "unknown";
    }
}

const char* ToString(KeyStatus status)
{
    switch (status) {
    case KeyStatus::Unknown:   return "unknown";
    case KeyStatus::Skipped:   return "skipped";
    case KeyStatus::Resolving: return "resolving";
    case KeyStatus::Resolved:  return "resolved";
    case KeyStatus::Failed:    return "failed";
    default:                   return "unknown";
    }
}

void Initialize(LogLevel minLevel, const char* logPath)
{
    SetLogLevel(minLevel);
    if (logPath && *logPath)
        g_logPath = logPath;

    {
        std::lock_guard<std::mutex> lock(g_logMutex);
        if (g_logFile.is_open())
            g_logFile.close();
        g_logFile.open(g_logPath, std::ios::out | std::ios::trunc);
    }

    g_lastFpsTime = std::chrono::steady_clock::now();
    g_lastFpsFrameCount = g_framesRendered.load(std::memory_order_relaxed);
    g_lastFps = 0.0;
    g_initialized.store(true, std::memory_order_release);

    Info("Diagnostics initialized. log=%s level=%s", g_logPath.c_str(), ToString(minLevel));
    if (!g_logFile.is_open())
        Warn("Diagnostics file logging is unavailable for %s", g_logPath.c_str());
}

void Shutdown()
{
    if (!g_initialized.load(std::memory_order_acquire))
        return;

    Info("Diagnostics shutting down.");
    std::lock_guard<std::mutex> lock(g_logMutex);
    if (g_logFile.is_open()) {
        g_logFile.flush();
        g_logFile.close();
    }
    g_initialized.store(false, std::memory_order_release);
}

bool IsInitialized()
{
    return g_initialized.load(std::memory_order_acquire);
}

void InitializeAimLog(const char* logPath)
{
    std::lock_guard<std::mutex> lock(g_aimLogMutex);
    if (logPath && *logPath)
        g_aimLogPath = logPath;

    if (g_aimLogFile.is_open())
        g_aimLogFile.close();

    g_aimLogFile.open(g_aimLogPath, std::ios::out | std::ios::trunc);
    g_aimLogInitialized.store(true, std::memory_order_release);
    g_aimLogLastFlushMs = GetTickCount64();

    if (g_aimLogFile.is_open()) {
        g_aimLogFile << "[" << BuildTimestamp() << "] [AIM] Aim diagnostics initialized. log="
            << g_aimLogPath << '\n';
        g_aimLogFile.flush();
    }
}

void ShutdownAimLog()
{
    std::lock_guard<std::mutex> lock(g_aimLogMutex);
    if (g_aimLogFile.is_open()) {
        g_aimLogFile << "[" << BuildTimestamp() << "] [AIM] Aim diagnostics shutting down.\n";
        g_aimLogFile.flush();
        g_aimLogFile.close();
    }
    g_aimLogInitialized.store(false, std::memory_order_release);
}

void Aim(const char* fmt, ...)
{
    if (!OW::Config::aimVerboseLog && !OW::Config::aimDryRun)
        return;

    va_list args;
    va_start(args, fmt);
    AimLogV(fmt, args);
    va_end(args);
}

void SetLogLineCapacity(size_t maxLines)
{
    if (maxLines == 0)
        maxLines = 1;

    std::lock_guard<std::mutex> lock(g_ringLogMutex);
    g_ringLogCapacity = maxLines;
    while (g_ringLogLines.size() > g_ringLogCapacity)
        g_ringLogLines.pop_front();
}

size_t GetLogLineCapacity()
{
    std::lock_guard<std::mutex> lock(g_ringLogMutex);
    return g_ringLogCapacity;
}

std::vector<std::string> GetLogLines()
{
    std::lock_guard<std::mutex> lock(g_ringLogMutex);
    return std::vector<std::string>(g_ringLogLines.begin(), g_ringLogLines.end());
}

void ClearLogLines()
{
    std::lock_guard<std::mutex> lock(g_ringLogMutex);
    g_ringLogLines.clear();
}

bool IsLogOverlayVisible()
{
    return g_logOverlayVisible.load(std::memory_order_acquire);
}

void SetLogOverlayVisible(bool visible)
{
    g_logOverlayVisible.store(visible, std::memory_order_release);
}

void SetLogLevel(LogLevel minLevel)
{
    g_minLevel.store(static_cast<int>(minLevel), std::memory_order_relaxed);
}

LogLevel GetLogLevel()
{
    return static_cast<LogLevel>(g_minLevel.load(std::memory_order_relaxed));
}

void Log(LogLevel level, const char* fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    LogV(level, fmt, args);
    va_end(args);
}

void Error(const char* fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    LogV(LogLevel::Error, fmt, args);
    va_end(args);
}

void Warn(const char* fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    LogV(LogLevel::Warn, fmt, args);
    va_end(args);
}

void Info(const char* fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    LogV(LogLevel::Info, fmt, args);
    va_end(args);
}

void Debug(const char* fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    LogV(LogLevel::Debug, fmt, args);
    va_end(args);
}

void Trace(const char* fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    LogV(LogLevel::Trace, fmt, args);
    va_end(args);
}

void RecordFrame()
{
    g_framesRendered.fetch_add(1, std::memory_order_relaxed);
}

void BeginRenderWorkloadFrame(bool boxPerfMode)
{
    g_renderWorkloadBoxPerfMode.store(boxPerfMode, std::memory_order_relaxed);
    g_renderWorkloadLinePrimitives.store(0, std::memory_order_relaxed);
    g_renderWorkloadRectPrimitives.store(0, std::memory_order_relaxed);
    g_renderWorkloadFilledRectPrimitives.store(0, std::memory_order_relaxed);
    g_renderWorkloadTextCalls.store(0, std::memory_order_relaxed);
    g_renderWorkloadIconCalls.store(0, std::memory_order_relaxed);
    g_renderWorkloadCornerBoxes.store(0, std::memory_order_relaxed);
    g_renderWorkloadFastBoxes.store(0, std::memory_order_relaxed);
}

void RecordRenderPrimitive(RenderPrimitiveKind kind, uint64_t count)
{
    if (count == 0)
        return;

    switch (kind) {
    case RenderPrimitiveKind::Line:
        g_renderWorkloadLinePrimitives.fetch_add(count, std::memory_order_relaxed);
        break;
    case RenderPrimitiveKind::Rect:
        g_renderWorkloadRectPrimitives.fetch_add(count, std::memory_order_relaxed);
        break;
    case RenderPrimitiveKind::FilledRect:
        g_renderWorkloadFilledRectPrimitives.fetch_add(count, std::memory_order_relaxed);
        break;
    case RenderPrimitiveKind::Text:
        g_renderWorkloadTextCalls.fetch_add(count, std::memory_order_relaxed);
        break;
    case RenderPrimitiveKind::Icon:
        g_renderWorkloadIconCalls.fetch_add(count, std::memory_order_relaxed);
        break;
    }
}

void RecordRenderBox(bool fastPath)
{
    if (fastPath)
        g_renderWorkloadFastBoxes.fetch_add(1, std::memory_order_relaxed);
    else
        g_renderWorkloadCornerBoxes.fetch_add(1, std::memory_order_relaxed);
}

void RecordDmaRead(bool success, std::chrono::steady_clock::duration latency)
{
    const auto us = std::chrono::duration_cast<std::chrono::microseconds>(latency).count();
    RecordDmaRead(success, us > 0 ? static_cast<uint64_t>(us) : 0, ScopedDmaCallsite::Current());
}

void RecordDmaRead(bool success, uint64_t latencyUs)
{
    RecordDmaRead(success, latencyUs, ScopedDmaCallsite::Current());
}

void RecordDmaRead(bool success, uint64_t latencyUs, DmaCallsite callsite)
{
    if (success)
        g_dmaReadSucceeded.fetch_add(1, std::memory_order_relaxed);
    else
        g_dmaReadFailed.fetch_add(1, std::memory_order_relaxed);

    g_dmaReadLatencyTotalUs.fetch_add(latencyUs, std::memory_order_relaxed);
    UpdateAtomicMin(g_dmaReadLatencyMinUs, latencyUs);
    UpdateAtomicMax(g_dmaReadLatencyMaxUs, latencyUs);

    RecordDmaSample(callsite, success, latencyUs);
}

#ifdef UNLEASHED_DIAGNOSTICS_DMA_RING_TEST
namespace DmaRingTest {
void Reset() {
    std::lock_guard<std::mutex> lock(g_dmaRingMutex);
    std::fill_n(g_dmaRing, kDmaRingCapacity, DmaSample{});
    g_dmaRingWrite.store(0);
    g_testGate.store(Gate::None);
    g_testEntered.store(false);
    g_testRelease.store(false);
    g_testClock.store(UINT64_MAX);
}
void SetClock(uint64_t tickMs) { g_testClock.store(tickMs); }
void Arm(Gate gate) {
    g_testEntered.store(false);
    g_testRelease.store(false);
    g_testGate.store(gate);
}
bool Entered() { return g_testEntered.load(); }
void Release() { g_testRelease.store(true); }
}
#endif

size_t DmaSampleCursor()
{
    return g_dmaRingWrite.load(std::memory_order_acquire);
}

void RecordDecryptFailure()
{
    g_decryptFailures.fetch_add(1, std::memory_order_relaxed);
}

void RecordInvalidEntity()
{
    g_invalidEntities.fetch_add(1, std::memory_order_relaxed);
}

void RecordSdkComponentKeyCacheHit()
{
    g_sdkComponentKeyCacheHit.fetch_add(1, std::memory_order_relaxed);
}

void RecordSdkComponentKeyCacheMiss()
{
    g_sdkComponentKeyCacheMiss.fetch_add(1, std::memory_order_relaxed);
}

void RecordSdkBeginFrame(SdkFrameSource source)
{
    switch (source) {
    case SdkFrameSource::Scan:
        g_sdkBeginFrameScan.fetch_add(1, std::memory_order_relaxed);
        break;
    case SdkFrameSource::Process:
        g_sdkBeginFrameProcess.fetch_add(1, std::memory_order_relaxed);
        break;
    default:
        g_sdkBeginFrameUnknown.fetch_add(1, std::memory_order_relaxed);
        break;
    }
}

DmaReadStats SnapshotDmaReadStats()
{
    return BuildDmaReadStats();
}

void RecordEntityScanCycle(size_t entityCount, double measuredHz)
{
    g_lastScanEntityCount.store(static_cast<uint64_t>(entityCount), std::memory_order_relaxed);
    g_entityScanCycles.fetch_add(1, std::memory_order_relaxed);
    if (measuredHz >= 0.0) {
        g_entityScanHzMilli.store(
            static_cast<uint64_t>(measuredHz * 1000.0 + 0.5),
            std::memory_order_relaxed);
    }
}

void RecordEntityProcessCycle(double measuredHz)
{
    g_entityProcessCycles.fetch_add(1, std::memory_order_relaxed);
    if (measuredHz >= 0.0) {
        g_entityProcessHzMilli.store(
            static_cast<uint64_t>(measuredHz * 1000.0 + 0.5),
            std::memory_order_relaxed);
    }
}

void RecordViewMatrixPublish()
{
    const uint64_t nowMs = GetTickCount64();
    const uint64_t nowUs = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
    const uint64_t previousUs =
        g_viewMatrixPublishLastTickUs.exchange(nowUs, std::memory_order_relaxed);
    g_viewMatrixPublishLastTickMs.store(nowMs, std::memory_order_relaxed);
    const uint64_t currentCycles =
        g_viewMatrixPublishCycles.fetch_add(1, std::memory_order_relaxed) + 1;

    const uint64_t rateWindowStartUs =
        g_viewMatrixPublishRateWindowStartUs.load(std::memory_order_relaxed);
    if (rateWindowStartUs == 0) {
        g_viewMatrixPublishRateWindowStartUs.store(nowUs, std::memory_order_relaxed);
        g_viewMatrixPublishRateWindowStartCycles.store(currentCycles, std::memory_order_relaxed);
    } else if (nowUs > rateWindowStartUs && nowUs - rateWindowStartUs >= 500000ULL) {
        const uint64_t startCycles =
            g_viewMatrixPublishRateWindowStartCycles.load(std::memory_order_relaxed);
        const uint64_t elapsedUs = nowUs - rateWindowStartUs;
        const uint64_t elapsedCycles = currentCycles - startCycles;
        g_viewMatrixPublishHzMilli.store(
            elapsedUs > 0 ? elapsedCycles * 1000000000ULL / elapsedUs : 0ULL,
            std::memory_order_relaxed);
        g_viewMatrixPublishRateWindowStartUs.store(nowUs, std::memory_order_relaxed);
        g_viewMatrixPublishRateWindowStartCycles.store(currentCycles, std::memory_order_relaxed);
    }

    if (previousUs == 0 || nowUs <= previousUs)
        return;

    const uint64_t intervalUs = nowUs - previousUs;
    const uint64_t intervalMs = (intervalUs + 500ULL) / 1000ULL;
    g_viewMatrixPublishLastIntervalUs.store(intervalUs, std::memory_order_relaxed);
    UpdateAtomicMax(g_viewMatrixPublishMaxIntervalUs, intervalUs);
    g_viewMatrixPublishLastIntervalMs.store(intervalMs, std::memory_order_relaxed);
    UpdateAtomicMax(g_viewMatrixPublishMaxIntervalMs, intervalMs);
}

void SetProcessTimerResolutionStatus(bool requested, bool enabled, uint32_t result)
{
    g_processTimerResolutionRequested.store(requested, std::memory_order_relaxed);
    g_processTimerResolutionEnabled.store(enabled, std::memory_order_relaxed);
    g_processTimerResolutionResult.store(result, std::memory_order_relaxed);
}

void SetViewMatrixTimingConfiguration(uint64_t requestedPeriodUs,
                                      uint64_t spinTailUs,
                                      bool aboveNormalRequested,
                                      bool aboveNormalApplied)
{
    g_viewMatrixRequestedPeriodUs.store(requestedPeriodUs, std::memory_order_relaxed);
    g_viewMatrixConfiguredSpinTailUs.store(spinTailUs, std::memory_order_relaxed);
    g_viewMatrixAboveNormalRequested.store(aboveNormalRequested, std::memory_order_relaxed);
    g_viewMatrixAboveNormalApplied.store(aboveNormalApplied, std::memory_order_relaxed);
}

void RecordViewMatrixTiming(uint64_t actualWaitUs,
                            uint64_t schedulerLatenessUs,
                            uint64_t dmaExecuteUs,
                            uint64_t cycleIntervalUs,
                            uint64_t sampleExecuteUs,
                            uint64_t missedPeriods)
{
    g_viewMatrixTimingSamples.fetch_add(1, std::memory_order_relaxed);
    g_viewMatrixMissedPeriods.fetch_add(missedPeriods, std::memory_order_relaxed);
    g_vmActualWaitUs.Record(actualWaitUs);
    g_vmSchedulerLatenessUs.Record(schedulerLatenessUs);
    g_vmDmaExecuteUs.Record(dmaExecuteUs);
    g_vmCycleIntervalUs.Record(cycleIntervalUs);
    g_vmSampleExecuteUs.Record(sampleExecuteUs);
}

void RecordRenderViewMatrixUse()
{
    g_renderViewMatrixUseCount.fetch_add(1, std::memory_order_relaxed);

    const uint64_t lastPublishTick =
        g_viewMatrixPublishLastTickMs.load(std::memory_order_relaxed);
    if (lastPublishTick == 0) {
        g_renderViewMatrixUseMissingPublish.fetch_add(1, std::memory_order_relaxed);
        g_renderViewMatrixUseLastAgeMs.store(0, std::memory_order_relaxed);
        return;
    }

    const uint64_t ageMs = GetTickCount64() - lastPublishTick;
    g_renderViewMatrixUseLastAgeMs.store(ageMs, std::memory_order_relaxed);
    UpdateAtomicMax(g_renderViewMatrixUseMaxAgeMs, ageMs);
    if (ageMs > 16)
        g_renderViewMatrixUseOver16Ms.fetch_add(1, std::memory_order_relaxed);
    if (ageMs > 33)
        g_renderViewMatrixUseOver33Ms.fetch_add(1, std::memory_order_relaxed);
    if (ageMs > 50)
        g_renderViewMatrixUseOver50Ms.fetch_add(1, std::memory_order_relaxed);
}

void RecordEntityPublish(size_t count)
{
    static std::atomic<uint64_t> lastTickUs{0};
    RecordHighResPublishCadence(
        g_entityPublishCycles,
        g_entityPublishHzMilli,
        g_entityPublishLastTickMs,
        lastTickUs,
        g_entityPublishLastIntervalMs,
        g_entityPublishMaxIntervalMs,
        count,
        &g_entityPublishLastCount);
}

namespace {
void RecordPresentChannel(PresentChannelAtomics& ch, size_t count, const PresentSourceCounts& src,
                          double predictionSumMs, double predictionMaxMs, uint64_t predictionSamples)
{
    RecordHighResPublishCadence(ch.cycles, ch.hzMilli, ch.lastTickMs, ch.lastTickUs, ch.lastIntervalMs, ch.maxIntervalMs, count, &ch.lastCount);
    ch.srcRaw.fetch_add(src.raw, std::memory_order_relaxed);
    ch.srcInterp.fetch_add(src.interp, std::memory_order_relaxed);
    ch.srcExtrap.fetch_add(src.extrap, std::memory_order_relaxed);
    ch.srcHold.fetch_add(src.hold, std::memory_order_relaxed);
    if (predictionSamples > 0) {
        const uint64_t sumUs = static_cast<uint64_t>((std::max)(0.0, predictionSumMs) * 1000.0 + 0.5);
        const uint64_t maxUs = static_cast<uint64_t>((std::max)(0.0, predictionMaxMs) * 1000.0 + 0.5);
        ch.predSamples.fetch_add(predictionSamples, std::memory_order_relaxed);
        ch.predTotalUs.fetch_add(sumUs, std::memory_order_relaxed);
        UpdateAtomicMax(ch.predMaxUs, maxUs);
    }
}
void SnapshotPresentChannel(const PresentChannelAtomics& ch, PublishCadenceStats& outPub,
                            PresentSourceCounts& outSrc, PresentPredictionStats& outPred)
{
    outPub = BuildPublishStats(ch.cycles, ch.hzMilli, ch.lastTickMs, ch.lastIntervalMs, ch.maxIntervalMs, &ch.lastCount);
    outSrc.raw = ch.srcRaw.load(std::memory_order_relaxed);
    outSrc.interp = ch.srcInterp.load(std::memory_order_relaxed);
    outSrc.extrap = ch.srcExtrap.load(std::memory_order_relaxed);
    outSrc.hold = ch.srcHold.load(std::memory_order_relaxed);
    outPred = BuildPresentPredictionStats(ch.predSamples, ch.predTotalUs, ch.predMaxUs);
}
} // namespace

void RecordEntityPresent(size_t count, const PresentSourceCounts& sourceCounts,
                         double predictionSumMs, double predictionMaxMs, uint64_t predictionSamples)
{
    RecordPresentChannel(g_entityPresentChannel, count, sourceCounts, predictionSumMs, predictionMaxMs, predictionSamples);
}

void RecordEntityRenderPresent(size_t count, const PresentSourceCounts& sourceCounts,
                               double predictionSumMs, double predictionMaxMs, uint64_t predictionSamples)
{
    RecordPresentChannel(g_entityRenderPresentChannel, count, sourceCounts, predictionSumMs, predictionMaxMs, predictionSamples);
}

void RecordEntitySnapshotCopy(size_t count, std::chrono::steady_clock::duration elapsed)
{
    RecordSnapshotCopy(
        g_entitySnapshotCopyCount,
        g_entitySnapshotCopyLastCount,
        g_entitySnapshotCopyLastUs,
        g_entitySnapshotCopyMaxUs,
        count,
        elapsed);
}

void RecordDynamicSnapshotCopy(size_t count, std::chrono::steady_clock::duration elapsed)
{
    RecordSnapshotCopy(
        g_dynamicSnapshotCopyCount,
        g_dynamicSnapshotCopyLastCount,
        g_dynamicSnapshotCopyLastUs,
        g_dynamicSnapshotCopyMaxUs,
        count,
        elapsed);
}

void SetEntityCount(size_t entityCount)
{
    g_entityCount.store(static_cast<uint64_t>(entityCount), std::memory_order_relaxed);
}

void SetDmaReady(bool ready)
{
    g_dmaReady.store(ready, std::memory_order_relaxed);
}

void SetProcessAttached(bool attached)
{
    g_processAttached.store(attached, std::memory_order_relaxed);
}

void SetKeyStatus(KeyStatus status, uint64_t key1, uint64_t key2)
{
    g_keyStatus.store(static_cast<int>(status), std::memory_order_relaxed);
    g_globalKey1.store(key1, std::memory_order_relaxed);
    g_globalKey2.store(key2, std::memory_order_relaxed);
}

void SetDmaProbeResult(bool attempted, bool succeeded, uint64_t address, uint16_t magic)
{
    g_dmaProbeAttempted.store(attempted, std::memory_order_relaxed);
    g_dmaProbeSucceeded.store(succeeded, std::memory_order_relaxed);
    g_dmaProbeAddress.store(address, std::memory_order_relaxed);
    g_dmaProbeMagic.store(static_cast<uint32_t>(magic), std::memory_order_relaxed);
}

void SetViewMatrixStatus(bool resolved, bool valid)
{
    g_viewMatrixResolved.store(resolved, std::memory_order_relaxed);
    g_viewMatrixValid.store(valid, std::memory_order_relaxed);
}

void RecordViewMatrixStability(bool acceptedLargeJump, bool transientRejected, float elementDelta)
{
    const float safeDelta = std::isfinite(elementDelta) ? std::fabs(elementDelta) : 0.0f;
    const uint64_t deltaMilli = static_cast<uint64_t>(safeDelta * 1000.0f + 0.5f);
    std::lock_guard<std::mutex> lock(g_snapshotStatsMutex);
    if (acceptedLargeJump) {
        ++g_viewMatrixStabilityStats.acceptedLargeJump;
        g_viewMatrixStabilityStats.lastAcceptedJumpDeltaMilli = deltaMilli;
        return;
    }
    ++g_viewMatrixStabilityStats.rejected;
    if (transientRejected) ++g_viewMatrixStabilityStats.transientRejected;
    g_viewMatrixLastRejectTickMs = GetTickCount64();
    g_viewMatrixStabilityStats.lastRejectDeltaMilli = deltaMilli;
    if (deltaMilli > g_viewMatrixStabilityStats.maxRejectDeltaMilli)
        g_viewMatrixStabilityStats.maxRejectDeltaMilli = deltaMilli;
}

void RecordProjectionGlobalJump(size_t matchedCount, float medianDxPx, float medianDyPx, float medianDeltaPx)
{
    const float safeDx = std::isfinite(medianDxPx) ? medianDxPx : 0.0f;
    const float safeDy = std::isfinite(medianDyPx) ? medianDyPx : 0.0f;
    const float safeDelta = std::isfinite(medianDeltaPx) ? std::fabs(medianDeltaPx) : 0.0f;
    const uint64_t deltaPx = static_cast<uint64_t>(safeDelta + 0.5f);
    std::lock_guard<std::mutex> lock(g_snapshotStatsMutex);
    ++g_projectionStabilityStats.globalJumpFrames;
    g_projectionLastGlobalJumpTickMs = GetTickCount64();
    g_projectionStabilityStats.lastGlobalJumpMatched = static_cast<uint64_t>(matchedCount);
    g_projectionStabilityStats.lastGlobalJumpMedianDxPx = static_cast<int64_t>(safeDx + (safeDx >= 0.0f ? 0.5f : -0.5f));
    g_projectionStabilityStats.lastGlobalJumpMedianDyPx = static_cast<int64_t>(safeDy + (safeDy >= 0.0f ? 0.5f : -0.5f));
    g_projectionStabilityStats.lastGlobalJumpDeltaPx = deltaPx;
    if (deltaPx > g_projectionStabilityStats.maxGlobalJumpDeltaPx)
        g_projectionStabilityStats.maxGlobalJumpDeltaPx = deltaPx;
}

void RecordOverlayCanvasBounds(int x, int y, uint32_t windowWidth, uint32_t windowHeight,
                               uint32_t clientWidth, uint32_t clientHeight,
                               bool visible, bool boundsChanged)
{
    std::lock_guard<std::mutex> lock(g_snapshotStatsMutex);
    g_overlayCanvasStats.x = x; g_overlayCanvasStats.y = y;
    g_overlayCanvasStats.windowWidth = windowWidth; g_overlayCanvasStats.windowHeight = windowHeight;
    g_overlayCanvasStats.clientWidth = clientWidth; g_overlayCanvasStats.clientHeight = clientHeight;
    g_overlayCanvasStats.visible = visible;
    if (boundsChanged) {
        ++g_overlayCanvasStats.boundsChanges;
        g_overlayCanvasLastBoundsChangeTickMs = GetTickCount64();
    }
}

void RecordOverlayCanvasFrame(uint32_t swapchainWidth, uint32_t swapchainHeight,
                              float displayWidth, float displayHeight,
                              bool swapchainResized)
{
    const int displayW = std::isfinite(displayWidth) ? static_cast<int>(displayWidth + 0.5f) : 0;
    const int displayH = std::isfinite(displayHeight) ? static_cast<int>(displayHeight + 0.5f) : 0;
    std::lock_guard<std::mutex> lock(g_snapshotStatsMutex);
    g_overlayCanvasStats.swapchainWidth = swapchainWidth; g_overlayCanvasStats.swapchainHeight = swapchainHeight;
    g_overlayCanvasStats.displayWidth = displayW; g_overlayCanvasStats.displayHeight = displayH;
    if (swapchainResized) {
        ++g_overlayCanvasStats.swapchainResizes;
        g_overlayCanvasLastSwapchainResizeTickMs = GetTickCount64();
    }
}

void SetRenderPipelineStatus(bool drawRadarCalled, bool playerInfoCalled, bool skillInfoCalled, bool entityListEmpty)
{
    g_renderDrawRadarCalled.store(drawRadarCalled, std::memory_order_relaxed);
    g_renderPlayerInfoCalled.store(playerInfoCalled, std::memory_order_relaxed);
    g_renderSkillInfoCalled.store(skillInfoCalled, std::memory_order_relaxed);
    g_renderEntityListEmpty.store(entityListEmpty, std::memory_order_relaxed);
}

void SetEntityProcessStats(const EntityProcessStats& stats)
{
    std::lock_guard<std::mutex> lock(g_snapshotStatsMutex);
    g_entityProcessStats = stats;
}

void SetRosterStats(const RosterStats& stats)
{
    std::lock_guard<std::mutex> lock(g_snapshotStatsMutex);
    g_rosterStats = stats;
}

void SetEntityScanDetailStats(const EntityScanDetailStats& stats)
{
    std::lock_guard<std::mutex> lock(g_entityScanDetailMutex);
    g_entityScanDetail = stats;
}

EntityScanDetailStats SnapshotEntityScanDetailStats()
{
    std::lock_guard<std::mutex> lock(g_entityScanDetailMutex);
    return g_entityScanDetail;
}

void SetEntityPipelineScanStats(const EntityPipelineScanStats& stats)
{
    std::lock_guard<std::mutex> lock(g_entityPipelineMutex);
    g_entityPipelineScan = stats;
}

void SetEntityPipelineProcessStats(const EntityPipelineProcessStats& stats)
{
    std::lock_guard<std::mutex> lock(g_entityPipelineMutex);
    g_entityPipelineProcess = stats;
}

void SetPlayerInfoStats(const PlayerInfoStats& stats)
{
    std::lock_guard<std::mutex> lock(g_snapshotStatsMutex);
    g_playerInfoStats = stats;
}

void SetLocalEntityStats(const LocalEntityStats& stats)
{
    std::lock_guard<std::mutex> lock(g_snapshotStatsMutex);
    g_localEntityStats = stats;
}

double RenderFps() { return UpdateFps(); }

StatusSnapshot Snapshot()
{
    const double currentFps = UpdateFps();
    StatusSnapshot snapshot{};
    snapshot.entityCount = static_cast<size_t>(g_entityCount.load(std::memory_order_relaxed));
    snapshot.lastScanEntityCount = static_cast<size_t>(g_lastScanEntityCount.load(std::memory_order_relaxed));
    snapshot.entityScanCycles = g_entityScanCycles.load(std::memory_order_relaxed);
    snapshot.entityProcessCycles = g_entityProcessCycles.load(std::memory_order_relaxed);
    snapshot.entityScanHz =
        static_cast<double>(g_entityScanHzMilli.load(std::memory_order_relaxed)) / 1000.0;
    snapshot.entityProcessHz =
        static_cast<double>(g_entityProcessHzMilli.load(std::memory_order_relaxed)) / 1000.0;
    snapshot.sdkCache.componentKeyCacheHitCount =
        g_sdkComponentKeyCacheHit.load(std::memory_order_relaxed);
    snapshot.sdkCache.componentKeyCacheMissCount =
        g_sdkComponentKeyCacheMiss.load(std::memory_order_relaxed);
    snapshot.sdkCache.beginFrameScanCount =
        g_sdkBeginFrameScan.load(std::memory_order_relaxed);
    snapshot.sdkCache.beginFrameProcessCount =
        g_sdkBeginFrameProcess.load(std::memory_order_relaxed);
    snapshot.sdkCache.beginFrameUnknownCount =
        g_sdkBeginFrameUnknown.load(std::memory_order_relaxed);
    snapshot.fps = currentFps;
    snapshot.viewMatrixPublish = BuildPublishStats(
        g_viewMatrixPublishCycles,
        g_viewMatrixPublishHzMilli,
        g_viewMatrixPublishLastTickMs,
        g_viewMatrixPublishLastIntervalMs,
        g_viewMatrixPublishMaxIntervalMs,
        nullptr);
    snapshot.viewMatrixPublish.lastIntervalUs =
        g_viewMatrixPublishLastIntervalUs.load(std::memory_order_relaxed);
    snapshot.viewMatrixPublish.maxIntervalUs =
        g_viewMatrixPublishMaxIntervalUs.load(std::memory_order_relaxed);
    snapshot.viewMatrixTiming.requestedPeriodUs =
        g_viewMatrixRequestedPeriodUs.load(std::memory_order_relaxed);
    snapshot.viewMatrixTiming.configuredSpinTailUs =
        g_viewMatrixConfiguredSpinTailUs.load(std::memory_order_relaxed);
    snapshot.viewMatrixTiming.processTimerResolutionRequested =
        g_processTimerResolutionRequested.load(std::memory_order_relaxed);
    snapshot.viewMatrixTiming.processTimerResolutionEnabled =
        g_processTimerResolutionEnabled.load(std::memory_order_relaxed);
    snapshot.viewMatrixTiming.processTimerResolutionResult =
        g_processTimerResolutionResult.load(std::memory_order_relaxed);
    snapshot.viewMatrixTiming.aboveNormalRequested =
        g_viewMatrixAboveNormalRequested.load(std::memory_order_relaxed);
    snapshot.viewMatrixTiming.aboveNormalApplied =
        g_viewMatrixAboveNormalApplied.load(std::memory_order_relaxed);
    snapshot.viewMatrixTiming.samples =
        g_viewMatrixTimingSamples.load(std::memory_order_relaxed);
    snapshot.viewMatrixTiming.missedPeriods =
        g_viewMatrixMissedPeriods.load(std::memory_order_relaxed);
    const double timingSamples = static_cast<double>(snapshot.viewMatrixTiming.samples);
    g_vmActualWaitUs.Read(timingSamples, snapshot.viewMatrixTiming.actualWaitAvgUs, snapshot.viewMatrixTiming.actualWaitLastUs, snapshot.viewMatrixTiming.actualWaitMaxUs);
    g_vmSchedulerLatenessUs.Read(timingSamples, snapshot.viewMatrixTiming.schedulerLatenessAvgUs, snapshot.viewMatrixTiming.schedulerLatenessLastUs, snapshot.viewMatrixTiming.schedulerLatenessMaxUs);
    g_vmDmaExecuteUs.Read(timingSamples, snapshot.viewMatrixTiming.dmaExecuteAvgUs, snapshot.viewMatrixTiming.dmaExecuteLastUs, snapshot.viewMatrixTiming.dmaExecuteMaxUs);
    g_vmCycleIntervalUs.Read(timingSamples, snapshot.viewMatrixTiming.cycleIntervalAvgUs, snapshot.viewMatrixTiming.cycleIntervalLastUs, snapshot.viewMatrixTiming.cycleIntervalMaxUs);
    g_vmSampleExecuteUs.Read(timingSamples, snapshot.viewMatrixTiming.sampleExecuteAvgUs, snapshot.viewMatrixTiming.sampleExecuteLastUs, snapshot.viewMatrixTiming.sampleExecuteMaxUs);
    snapshot.entityPublish = BuildPublishStats(
        g_entityPublishCycles, g_entityPublishHzMilli, g_entityPublishLastTickMs,
        g_entityPublishLastIntervalMs, g_entityPublishMaxIntervalMs, &g_entityPublishLastCount);
    SnapshotPresentChannel(g_entityPresentChannel, snapshot.entityPresent, snapshot.entityPresentSources, snapshot.entityPresentPrediction);
    SnapshotPresentChannel(g_entityRenderPresentChannel, snapshot.entityRenderPresent, snapshot.entityRenderPresentSources, snapshot.entityRenderPresentPrediction);
    snapshot.entitySnapshotCopy = BuildSnapshotCopyStats(
        g_entitySnapshotCopyCount,
        g_entitySnapshotCopyLastCount,
        g_entitySnapshotCopyLastUs,
        g_entitySnapshotCopyMaxUs);
    snapshot.dynamicSnapshotCopy = BuildSnapshotCopyStats(
        g_dynamicSnapshotCopyCount,
        g_dynamicSnapshotCopyLastCount,
        g_dynamicSnapshotCopyLastUs,
        g_dynamicSnapshotCopyMaxUs);
    snapshot.renderViewMatrixUse = BuildViewMatrixConsumerStats();

    snapshot.dmaReads = BuildDmaReadStats();
    snapshot.dmaWindow = GetDmaWindowStats(2500);

    snapshot.errors.failedDmaReads = snapshot.dmaReads.failed;
    snapshot.errors.decryptFailures = g_decryptFailures.load(std::memory_order_relaxed);
    snapshot.errors.invalidEntities = g_invalidEntities.load(std::memory_order_relaxed);

    snapshot.dmaReady = g_dmaReady.load(std::memory_order_relaxed);
    snapshot.processAttached = g_processAttached.load(std::memory_order_relaxed);
    snapshot.keyStatus = static_cast<KeyStatus>(g_keyStatus.load(std::memory_order_relaxed));
    snapshot.globalKey1 = g_globalKey1.load(std::memory_order_relaxed);
    snapshot.globalKey2 = g_globalKey2.load(std::memory_order_relaxed);
    snapshot.dmaProbeAttempted = g_dmaProbeAttempted.load(std::memory_order_relaxed);
    snapshot.dmaProbeSucceeded = g_dmaProbeSucceeded.load(std::memory_order_relaxed);
    snapshot.dmaProbeAddress = g_dmaProbeAddress.load(std::memory_order_relaxed);
    snapshot.dmaProbeMagic = static_cast<uint16_t>(g_dmaProbeMagic.load(std::memory_order_relaxed));
    snapshot.viewMatrixResolved = g_viewMatrixResolved.load(std::memory_order_relaxed);
    snapshot.viewMatrixValid = g_viewMatrixValid.load(std::memory_order_relaxed);
    snapshot.renderDrawRadarCalled = g_renderDrawRadarCalled.load(std::memory_order_relaxed);
    snapshot.renderPlayerInfoCalled = g_renderPlayerInfoCalled.load(std::memory_order_relaxed);
    snapshot.renderSkillInfoCalled = g_renderSkillInfoCalled.load(std::memory_order_relaxed);
    snapshot.renderEntityListEmpty = g_renderEntityListEmpty.load(std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(g_renderWorkloadMutex);
        snapshot.renderWorkload = g_lastRenderWorkload;
    }
    {
        std::lock_guard<std::mutex> lock(g_snapshotStatsMutex);
        const uint64_t nowMs = GetTickCount64();
        auto safeAgeMs = [nowMs](uint64_t tickMs) noexcept -> uint64_t {
            return (tickMs != 0 && nowMs >= tickMs) ? (nowMs - tickMs) : 0;
        };
        snapshot.roster = g_rosterStats;
        snapshot.entityProcess = g_entityProcessStats;
        snapshot.playerInfo = g_playerInfoStats;
        snapshot.localEntity = g_localEntityStats;
        snapshot.viewMatrixStability = g_viewMatrixStabilityStats;
        snapshot.viewMatrixStability.lastRejectAgeMs = safeAgeMs(g_viewMatrixLastRejectTickMs);
        snapshot.projectionStability = g_projectionStabilityStats;
        snapshot.projectionStability.lastGlobalJumpAgeMs = safeAgeMs(g_projectionLastGlobalJumpTickMs);
        snapshot.overlayCanvas = g_overlayCanvasStats;
        snapshot.overlayCanvas.lastBoundsChangeAgeMs = safeAgeMs(g_overlayCanvasLastBoundsChangeTickMs);
        snapshot.overlayCanvas.lastSwapchainResizeAgeMs = safeAgeMs(g_overlayCanvasLastSwapchainResizeTickMs);
    }
    {
        std::lock_guard<std::mutex> lock(g_entityScanDetailMutex);
        snapshot.entityScanDetail = g_entityScanDetail;
    }
    {
        std::lock_guard<std::mutex> lock(g_entityPipelineMutex);
        snapshot.entityPipelineScan = g_entityPipelineScan;
        snapshot.entityPipelineProcess = g_entityPipelineProcess;
    }
    return snapshot;
}

void DumpStatus()
{
    const StatusSnapshot snapshot = Snapshot();

    Info("STATUS entities=%zu last_scan=%zu scan_cycles=%llu process_cycles=%llu scan_hz=%.1f process_hz=%.1f roster[fresh/dead/missing/expired/hero_change]=%zu/%zu/%zu/%zu/%zu fps=%.1f dma_reads=%llu ok=%llu fail=%llu latency_us[min/avg/max]=%llu/%llu/%llu errors[dma/decrypt/invalid]=%llu/%llu/%llu key=%s key1=0x%llX key2=0x%llX dma=%s process=%s",
        snapshot.entityCount,
        snapshot.lastScanEntityCount,
        static_cast<unsigned long long>(snapshot.entityScanCycles),
        static_cast<unsigned long long>(snapshot.entityProcessCycles),
        snapshot.entityScanHz,
        snapshot.entityProcessHz,
        snapshot.roster.fresh,
        snapshot.roster.dead,
        snapshot.roster.missing,
        snapshot.roster.expired,
        snapshot.roster.heroChanged,
        snapshot.fps,
        static_cast<unsigned long long>(snapshot.dmaReads.total),
        static_cast<unsigned long long>(snapshot.dmaReads.succeeded),
        static_cast<unsigned long long>(snapshot.dmaReads.failed),
        static_cast<unsigned long long>(snapshot.dmaReads.minLatencyUs),
        static_cast<unsigned long long>(snapshot.dmaReads.avgLatencyUs),
        static_cast<unsigned long long>(snapshot.dmaReads.maxLatencyUs),
        static_cast<unsigned long long>(snapshot.errors.failedDmaReads),
        static_cast<unsigned long long>(snapshot.errors.decryptFailures),
        static_cast<unsigned long long>(snapshot.errors.invalidEntities),
        ToString(snapshot.keyStatus),
        static_cast<unsigned long long>(snapshot.globalKey1),
        static_cast<unsigned long long>(snapshot.globalKey2),
        snapshot.dmaReady ? "ready" : "not-ready",
        snapshot.processAttached ? "attached" : "not-attached");

    Info("STATUS-SDK begin_frame[scan/process/unknown]=%llu/%llu/%llu component_key_cache[hit/miss]=%llu/%llu.",
        static_cast<unsigned long long>(snapshot.sdkCache.beginFrameScanCount),
        static_cast<unsigned long long>(snapshot.sdkCache.beginFrameProcessCount),
        static_cast<unsigned long long>(snapshot.sdkCache.beginFrameUnknownCount),
        static_cast<unsigned long long>(snapshot.sdkCache.componentKeyCacheHitCount),
        static_cast<unsigned long long>(snapshot.sdkCache.componentKeyCacheMissCount));

    Info("STATUS-CADENCE render_fps=%.1f viewmatrix_pub_hz=%.1f age_ms=%llu interval_us[last/max]=%llu/%llu timing_us[wait_avg=%.1f late_avg=%.1f dma_avg=%.1f cycle_avg=%.1f execute_avg=%.1f] missed_periods=%llu render_vm_age_ms[last/max]=%llu/%llu stale[16/33/50]=%llu/%llu/%llu entity_pub_hz=%.1f age_ms=%llu count=%zu interval_ms[last/max]=%llu/%llu snapshot_copy_ms[entities last/max=%.3f/%.3f dynamic last/max=%.3f/%.3f].",
        snapshot.fps,
        snapshot.viewMatrixPublish.hz,
        static_cast<unsigned long long>(snapshot.viewMatrixPublish.ageMs),
        static_cast<unsigned long long>(snapshot.viewMatrixPublish.lastIntervalUs),
        static_cast<unsigned long long>(snapshot.viewMatrixPublish.maxIntervalUs),
        snapshot.viewMatrixTiming.actualWaitAvgUs,
        snapshot.viewMatrixTiming.schedulerLatenessAvgUs,
        snapshot.viewMatrixTiming.dmaExecuteAvgUs,
        snapshot.viewMatrixTiming.cycleIntervalAvgUs,
        snapshot.viewMatrixTiming.sampleExecuteAvgUs,
        static_cast<unsigned long long>(snapshot.viewMatrixTiming.missedPeriods),
        static_cast<unsigned long long>(snapshot.renderViewMatrixUse.lastAgeMs),
        static_cast<unsigned long long>(snapshot.renderViewMatrixUse.maxAgeMs),
        static_cast<unsigned long long>(snapshot.renderViewMatrixUse.over16Ms),
        static_cast<unsigned long long>(snapshot.renderViewMatrixUse.over33Ms),
        static_cast<unsigned long long>(snapshot.renderViewMatrixUse.over50Ms),
        snapshot.entityPublish.hz,
        static_cast<unsigned long long>(snapshot.entityPublish.ageMs),
        snapshot.entityPublish.lastCount,
        static_cast<unsigned long long>(snapshot.entityPublish.lastIntervalMs),
        static_cast<unsigned long long>(snapshot.entityPublish.maxIntervalMs),
        snapshot.entitySnapshotCopy.lastMs,
        snapshot.entitySnapshotCopy.maxMs,
        snapshot.dynamicSnapshotCopy.lastMs,
        snapshot.dynamicSnapshotCopy.maxMs);
}

void SetRenderThread()
{
    g_renderThreadId.store(static_cast<uint64_t>(GetCurrentThreadId()), std::memory_order_relaxed);
    Info("Render thread registered. tid=%lu", GetCurrentThreadId());
}

void RecordFrameTiming(const FrameTiming& timing, double slowThresholdMs)
{
    // Collect render-thread DMA counters before resetting
    const uint64_t frameDmaReads = g_frameDmaReads.load(std::memory_order_relaxed);
    const uint64_t frameDmaFailures = g_frameDmaFailures.load(std::memory_order_relaxed);
    const uint64_t frameDmaTotalUs = g_frameDmaTotalUs.load(std::memory_order_relaxed);
    const uint64_t frameDmaMaxUs = g_frameDmaMaxUs.load(std::memory_order_relaxed);
    ResetFrameDmaCounters();

    RenderWorkloadStats workload{};
    workload.boxPerfMode = g_renderWorkloadBoxPerfMode.load(std::memory_order_relaxed);
    workload.totalMs = timing.totalMs;
    workload.renderCallbackMs = timing.renderCallbackMs;
    workload.presentMs = timing.presentMs;
    workload.linePrimitives = g_renderWorkloadLinePrimitives.load(std::memory_order_relaxed);
    workload.rectPrimitives = g_renderWorkloadRectPrimitives.load(std::memory_order_relaxed);
    workload.filledRectPrimitives = g_renderWorkloadFilledRectPrimitives.load(std::memory_order_relaxed);
    workload.textCalls = g_renderWorkloadTextCalls.load(std::memory_order_relaxed);
    workload.iconCalls = g_renderWorkloadIconCalls.load(std::memory_order_relaxed);
    workload.cornerBoxes = g_renderWorkloadCornerBoxes.load(std::memory_order_relaxed);
    workload.fastBoxes = g_renderWorkloadFastBoxes.load(std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(g_renderWorkloadMutex);
        g_lastRenderWorkload = workload;
    }

    if (timing.totalMs <= slowThresholdMs)
        return;

    const uint64_t nowMs = GetTickCount64();
    ++g_slowFrameWindowCount;
    g_slowFrameWindowMaxTotalMs = (std::max)(g_slowFrameWindowMaxTotalMs, timing.totalMs);
    g_slowFrameWindowMaxRenderMs = (std::max)(g_slowFrameWindowMaxRenderMs, timing.renderCallbackMs);
    g_slowFrameWindowMaxPresentMs = (std::max)(g_slowFrameWindowMaxPresentMs, timing.presentMs);
    g_slowFrameWindowMaxRtDmaReads =
        (std::max)(g_slowFrameWindowMaxRtDmaReads, frameDmaReads);
    g_slowFrameWindowMaxRtDmaUs =
        (std::max)(g_slowFrameWindowMaxRtDmaUs, frameDmaMaxUs);

    if (g_slowFrameLastLogMs != 0 &&
        nowMs - g_slowFrameLastLogMs < kSlowFrameLogIntervalMs) {
        return;
    }

    const uint64_t slowFrameCount = g_slowFrameWindowCount;
    const double maxTotalMs = g_slowFrameWindowMaxTotalMs;
    const double maxRenderMs = g_slowFrameWindowMaxRenderMs;
    const double maxPresentMs = g_slowFrameWindowMaxPresentMs;
    const uint64_t maxRtDmaReads = g_slowFrameWindowMaxRtDmaReads;
    const uint64_t maxRtDmaUs = g_slowFrameWindowMaxRtDmaUs;
    g_slowFrameWindowCount = 0;
    g_slowFrameWindowMaxTotalMs = 0.0;
    g_slowFrameWindowMaxRenderMs = 0.0;
    g_slowFrameWindowMaxPresentMs = 0.0;
    g_slowFrameWindowMaxRtDmaReads = 0;
    g_slowFrameWindowMaxRtDmaUs = 0;
    g_slowFrameLastLogMs = nowMs;

    // Slow frame -- grab a recent DMA window for correlation only when logging.
    const DmaWindowStats dmaWindow = GetDmaWindowStats(100);

    // Build per-callsite breakdown string
    char callsiteDetail[512] = {};
    int off = 0;
    for (int i = 0; i < static_cast<int>(DmaCallsite::Count); ++i) {
        if (dmaWindow.perCallsiteReads[i] == 0 && dmaWindow.perCallsiteMaxUs[i] == 0)
            continue;
        off += std::snprintf(callsiteDetail + off, sizeof(callsiteDetail) - off,
            "%s[rd=%llu mx=%lluus] ",
            ToString(static_cast<DmaCallsite>(i)),
            static_cast<unsigned long long>(dmaWindow.perCallsiteReads[i]),
            static_cast<unsigned long long>(dmaWindow.perCallsiteMaxUs[i]));
    }
    if (off == 0) {
        std::snprintf(callsiteDetail, sizeof(callsiteDetail), "(no DMA in window)");
    }

    Warn("SLOW_FRAME total=%.1fms render=%.1fms present=%.1fms "
         "slowCount=%llu max[total=%.1fms render=%.1fms present=%.1fms rtDmaReads=%llu rtDmaMax=%lluus] "
         "rtDma[reads=%llu fail=%llu total=%lluus max=%lluus] "
         "dma100ms[reads=%llu fail=%llu max=%lluus] %s",
         timing.totalMs,
         timing.renderCallbackMs,
         timing.presentMs,
         static_cast<unsigned long long>(slowFrameCount),
         maxTotalMs,
         maxRenderMs,
         maxPresentMs,
         static_cast<unsigned long long>(maxRtDmaReads),
         static_cast<unsigned long long>(maxRtDmaUs),
         static_cast<unsigned long long>(frameDmaReads),
         static_cast<unsigned long long>(frameDmaFailures),
         static_cast<unsigned long long>(frameDmaTotalUs),
         static_cast<unsigned long long>(frameDmaMaxUs),
         static_cast<unsigned long long>(dmaWindow.totalReads),
         static_cast<unsigned long long>(dmaWindow.failedReads),
         static_cast<unsigned long long>(dmaWindow.maxLatencyUs),
         callsiteDetail);
}

DmaWindowStats GetDmaRangeStats(size_t beginCursor, size_t endCursor)
{
    DmaWindowStats stats{};
    if (endCursor <= beginCursor)
        return stats;

    const auto snapshot = CopyDmaSamples(beginCursor, endCursor);
    for (const auto& sample : snapshot.samples)
        AccumulateDmaSample(stats, sample);

    return stats;
}

std::vector<DmaSlowReadSample> GetDmaSlowReadSamples(
    uint64_t windowMs,
    uint64_t minLatencyUs,
    size_t maxSamples)
{
    std::vector<DmaSlowReadSample> samples;
    if (maxSamples == 0)
        return samples;

    maxSamples = (std::min<size_t>)(maxSamples, 128);

    const auto snapshot = CopyDmaSamples(0, (std::numeric_limits<size_t>::max)());
    const uint64_t now = snapshot.now;
    const uint64_t cutoff = (now > windowMs) ? (now - windowMs) : 0;
    const size_t count = snapshot.samples.size();

    samples.reserve((std::min<size_t>)(maxSamples, count));
    for (size_t i = 0; i < count; ++i) {
        const size_t cursor = snapshot.begin + i;
        const DmaSample& s = snapshot.samples[i];
        if (s.timestampMs == 0 || s.timestampMs < cutoff || s.latencyUs < minLatencyUs)
            continue;

        DmaSlowReadSample sample{};
        sample.sequence = static_cast<uint64_t>(cursor);
        sample.threadId = s.threadId;
        sample.completedTickMs = s.timestampMs;
        sample.startedTickMs = s.timestampMs >= ((s.latencyUs + 999) / 1000)
            ? s.timestampMs - ((s.latencyUs + 999) / 1000)
            : 0;
        sample.completedAgeMs = now >= s.timestampMs ? now - s.timestampMs : 0;
        sample.startedAgeMs = sample.completedAgeMs + ((s.latencyUs + 999) / 1000);
        sample.latencyUs = s.latencyUs;
        sample.callsite = s.callsite;
        sample.success = s.success;
        samples.push_back(sample);
        if (samples.size() > maxSamples)
            samples.erase(samples.begin());
    }

    return samples;
}

DmaWindowStats GetDmaWindowStats(uint64_t windowMs)
{
    DmaWindowStats stats{};
    stats.windowMs = windowMs;
    const auto snapshot = CopyDmaSamples(0, (std::numeric_limits<size_t>::max)());
    const uint64_t now = snapshot.now;
    const uint64_t cutoff = (now > windowMs) ? (now - windowMs) : 0;
    for (const auto& s : snapshot.samples) {
        if (s.timestampMs < cutoff)
            continue;

        AccumulateDmaSample(stats, s);
    }

    return stats;
}

} // namespace Diagnostics
