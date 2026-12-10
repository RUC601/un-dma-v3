#pragma once

#include "Memory/Memory.h"
#include "Utils/Diagnostics.hpp"

#include <Windows.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cctype>
#include <cwchar>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace KeyState {

    inline constexpr DWORD kSystemPid = 4;
    inline constexpr DWORD kInvalidSessionSlotIndex = MAXDWORD;

    inline constexpr size_t kKeyStateByteCount = 256 * 2 / 8;
    using KeyStateBitmap = std::array<uint8_t, kKeyStateByteCount>;

    struct KeyStateVkSample {
        int vk = 0;
        bool valid = false;
        bool available = false;
        size_t byteIndex = 0;
        uint8_t rawByte = 0;
        uint8_t downMask = 0;
        bool down = false;
    };

    // Windows stores two bits per VK in the compact gafAsyncKeyState bitmap.
    inline KeyStateBitmap keyStateBitmap{};
    inline std::mutex keyStateMutex;
    inline std::atomic<bool> initialized{ false };
    // Resolver readiness and sample availability are separate states.
    inline std::atomic<bool> sampleAvailable{ false };
    inline std::atomic<DWORD> lastSampleBytes{ 0 };
    inline std::atomic<uint64_t> lastSuccessfulSampleMs{ 0 };
    inline constexpr uint64_t kSampleMaxAgeMs = 100;
    inline constexpr unsigned kReadFailuresBeforeResolve = 5;
    inline constexpr uint64_t kResolverRetryBackoffMs = 5000;
    inline constexpr uint64_t kSimResolverRetryBackoffMs = 250;
    inline constexpr uint64_t kSimKeyStateSentinelAddr = 0x53494D4B45595354ULL; // "SIMKEYST"
    inline std::atomic<unsigned> consecutiveReadFailures{ 0 };
    inline std::atomic<uint64_t> nextResolveAttemptMs{ 0 };
    inline std::atomic<bool> running{ false };
    inline std::atomic<bool> resolverStopRequested{ false };
    inline std::thread pollingThread;
    inline std::mutex pollingLifecycleMutex;
    inline std::mutex pollingWaitMutex;
    inline std::condition_variable pollingWaitCondition;
    inline std::atomic<uint64_t> gafAsyncKeyStateAddr{ 0 };

    inline int pollIntervalMs = 10;
    inline constexpr size_t kMaxColdChunkBytes = 32 * 1024;
    inline constexpr int kDetachedPollIntervalMs = 12;
    inline constexpr int kIdlePollIntervalMs = 10;
    inline constexpr int kActivePollIntervalMs = 3;
    inline constexpr uint64_t kActiveHoldoverMs = 1500;

    enum class PollMode : uint8_t {
        Detached = 0,
        AttachedIdle = 1,
        AttachedActive = 2,
    };

    struct AdaptivePollDecision {
        PollMode mode = PollMode::Detached;
        int intervalMs = kDetachedPollIntervalMs;
    };

    using HostInputAuxPollFn = void (*)();
    inline std::atomic<HostInputAuxPollFn> hostInputAuxPollFn{ nullptr };
    inline std::atomic<bool> remoteCursorActive{ false };
    inline std::atomic<bool> externalArmedHint{ false };
    inline std::atomic<uint64_t> lastActiveInputMs{ 0 };
    inline std::atomic<int> effectivePollIntervalMs{ kDetachedPollIntervalMs };
    inline std::atomic<PollMode> currentPollMode{ PollMode::Detached };

    inline void RegisterHostInputAuxPoll(HostInputAuxPollFn fn) noexcept
    {
        hostInputAuxPollFn.store(fn, std::memory_order_release);
    }

    inline void SetRemoteCursorActive(bool active) noexcept
    {
        remoteCursorActive.store(active, std::memory_order_release);
        if (active)
            lastActiveInputMs.store(GetTickCount64(), std::memory_order_release);
    }

    inline void SetArmedHint(bool armed) noexcept
    {
        externalArmedHint.store(armed, std::memory_order_release);
        if (armed)
            lastActiveInputMs.store(GetTickCount64(), std::memory_order_release);
    }

    inline void NotifyInputActivity(uint64_t nowMs = GetTickCount64()) noexcept
    {
        lastActiveInputMs.store(nowMs, std::memory_order_release);
    }

    inline bool HasAnyKeyDownInBitmap(const KeyStateBitmap& bitmap) noexcept
    {
        for (size_t i = 0; i < bitmap.size(); ++i) {
            // Skip VK 0 (bits 0..1 of byte 0); bit 0 of every 2-bit VK slot is the down bit.
            const uint8_t mask = (i == 0) ? 0x54u : 0x55u;
            if ((bitmap[i] & mask) != 0)
                return true;
        }
        return false;
    }

    inline AdaptivePollDecision SelectAdaptivePollInterval(
        bool processAttached,
        bool dmaReady,
        bool sampleFresh,
        bool anyKeyDown,
        bool cursorActive,
        bool armedHint,
        uint64_t lastActivityMs,
        uint64_t nowMs) noexcept
    {
        if (!processAttached)
            return { PollMode::Detached, kDetachedPollIntervalMs };
        if (!dmaReady)
            return { PollMode::AttachedIdle, kIdlePollIntervalMs };

        const bool inHoldover =
            lastActivityMs != 0 &&
            nowMs >= lastActivityMs &&
            (nowMs - lastActivityMs) <= kActiveHoldoverMs;
        if (cursorActive || armedHint || (sampleFresh && anyKeyDown) || inHoldover)
            return { PollMode::AttachedActive, kActivePollIntervalMs };
        return { PollMode::AttachedIdle, kIdlePollIntervalMs };
    }

    inline std::string kernelModuleName = "win32kbase.sys";
    inline std::atomic<size_t> keyStateByteCount{ kKeyStateByteCount };
    inline std::atomic<int> keyStateReadPid{ static_cast<int>(kSystemPid) };
    inline std::atomic<bool> keyStateReadUsesKernelMemory{ true };
    inline std::atomic<DWORD> detectedBuild{ 0 };
    inline std::atomic<DWORD> resolvedSessionId{ 0 };
    inline std::atomic<DWORD> resolvedSlotIndex{ kInvalidSessionSlotIndex };
    inline std::atomic<uint64_t> resolvedModuleBase{ 0 };
    inline std::atomic<uint64_t> resolvedSlotsRva{ 0 };
    inline std::atomic<uint64_t> resolvedSlotsPointer{ 0 };
    inline std::atomic<uint64_t> resolvedKeyStateOffset{ 0 };
    inline std::atomic<DWORD> resolvedProxyPid{ 0 };
    inline std::atomic<DWORD> resolvedProxySessionId{ 0 };
    inline std::atomic<bool> resolvedViaAutoTable{ false };
    inline std::atomic<unsigned> resolverCandidateLogCount{ 0 };
    inline std::mutex resolverDiagnosticsMutex;
    inline std::string resolvedProfileLabel = "none";
    inline std::string resolvedModuleName = "win32kbase.sys";
    inline std::string resolvedMethod = "unresolved";
    inline std::string resolvedSlotsMethod = "none";
    inline std::string resolvedKeyOffsetMethod = "none";
    inline std::string lastResolverFailureDetails;

    struct ResolverDiagnostics {
        DWORD build = 0;
        std::string profile;
        std::string module;
        std::string method;
        std::string slotsMethod;
        std::string keyOffsetMethod;
        uint64_t moduleBase = 0;
        uint64_t slotsRva = 0;
        uint64_t slotsPointer = 0;
        uint64_t keyStateOffset = 0;
        DWORD proxyPid = 0;
        DWORD proxySessionId = 0;
        DWORD resolvedSessionId = 0;
        DWORD resolvedSlotIndex = kInvalidSessionSlotIndex;
        bool readUsesKernelMemory = true;
        bool sampleAvailable = false;
        DWORD lastSampleBytes = 0;
        uint64_t lastSuccessfulSampleMs = 0;
        std::string lastFailureDetails;
    };

    struct KeyboardProxyProcess {
        DWORD pid = 0;
        DWORD sessionId = 0;
        std::string name;
    };

    struct SessionSlotsProfile {
        DWORD minBuild = 0;
        const char* label = "";
        const char* moduleName = "";
        uint64_t slotsRva = 0;
        uint64_t keyStateOffset = 0;
    };

    struct KernelModuleInfo {
        uint64_t base = 0;
        uint64_t size = 0;
        std::string name;
    };

    struct ResolverValueCandidate {
        uint64_t value = 0;
        const char* method = "";
    };

    enum class HotkeyInputSource : uint8_t {
        DmaKeyState,
        LocalAsyncFallback,
    };

    inline HotkeyInputSource SelectHotkeyInputSource(bool dmaReady)
    {
        // The host input source never changes when its resolver is unavailable.
        (void)dmaReady;
        return HotkeyInputSource::DmaKeyState;
    }

    inline bool ResolveSelectedInputDown(
        HotkeyInputSource source,
        bool dmaDown,
        bool localDown)
    {
        return source == HotkeyInputSource::DmaKeyState ? dmaDown : localDown;
    }

    inline const char* HotkeyInputSourceLabel(HotkeyInputSource source)
    {
        return source == HotkeyInputSource::DmaKeyState
            ? "dma_keystate"
            : "local_async_fallback";
    }

    inline bool IsDmaKeyStateReady()
    {
        return initialized.load(std::memory_order_acquire) &&
            gafAsyncKeyStateAddr.load(std::memory_order_acquire) != 0;
    }

    inline bool IsSampleTimestampFresh(uint64_t sampledAtMs, uint64_t nowMs)
    {
        return sampledAtMs != 0 && nowMs >= sampledAtMs &&
            nowMs - sampledAtMs <= kSampleMaxAgeMs;
    }

    // Call while holding keyStateMutex when the result is used with the bitmap.
    inline bool HasFreshSample(uint64_t nowMs)
    {
        return IsDmaKeyStateReady() && sampleAvailable.load(std::memory_order_acquire) &&
            IsSampleTimestampFresh(lastSuccessfulSampleMs.load(std::memory_order_acquire), nowMs);
    }

    inline void SetResolverDiagnosticText(
        const char* profile,
        const char* module,
        const char* method,
        const char* slotsMethod,
        const char* keyOffsetMethod)
    {
        std::lock_guard<std::mutex> lock(resolverDiagnosticsMutex);
        resolvedProfileLabel = profile ? profile : "none";
        resolvedModuleName = module ? module : "";
        resolvedMethod = method ? method : "unresolved";
        resolvedSlotsMethod = slotsMethod ? slotsMethod : "none";
        resolvedKeyOffsetMethod = keyOffsetMethod ? keyOffsetMethod : "none";
    }

    inline void SetResolverFailureDetails(const std::string& details)
    {
        std::lock_guard<std::mutex> lock(resolverDiagnosticsMutex);
        lastResolverFailureDetails = details;
    }

    inline ResolverDiagnostics SnapshotResolverDiagnostics()
    {
        ResolverDiagnostics snapshot{};
        snapshot.build = detectedBuild.load(std::memory_order_acquire);
        snapshot.moduleBase = resolvedModuleBase.load(std::memory_order_acquire);
        snapshot.slotsRva = resolvedSlotsRva.load(std::memory_order_acquire);
        snapshot.slotsPointer = resolvedSlotsPointer.load(std::memory_order_acquire);
        snapshot.keyStateOffset = resolvedKeyStateOffset.load(std::memory_order_acquire);
        snapshot.proxyPid = resolvedProxyPid.load(std::memory_order_acquire);
        snapshot.proxySessionId = resolvedProxySessionId.load(std::memory_order_acquire);
        snapshot.resolvedSessionId = resolvedSessionId.load(std::memory_order_acquire);
        snapshot.resolvedSlotIndex = resolvedSlotIndex.load(std::memory_order_acquire);
        snapshot.readUsesKernelMemory = keyStateReadUsesKernelMemory.load(std::memory_order_acquire);
        snapshot.sampleAvailable = HasFreshSample(GetTickCount64());
        snapshot.lastSampleBytes = lastSampleBytes.load(std::memory_order_acquire);
        snapshot.lastSuccessfulSampleMs = lastSuccessfulSampleMs.load(std::memory_order_acquire);

        std::lock_guard<std::mutex> lock(resolverDiagnosticsMutex);
        snapshot.profile = resolvedProfileLabel;
        snapshot.module = resolvedModuleName;
        snapshot.method = resolvedMethod;
        snapshot.slotsMethod = resolvedSlotsMethod;
        snapshot.keyOffsetMethod = resolvedKeyOffsetMethod;
        snapshot.lastFailureDetails = lastResolverFailureDetails;
        return snapshot;
    }

    inline bool EqualsNoCase(const char* lhs, const char* rhs)
    {
        if (!lhs || !rhs)
            return false;

        while (*lhs && *rhs) {
            const char a = static_cast<char>(std::tolower(static_cast<unsigned char>(*lhs)));
            const char b = static_cast<char>(std::tolower(static_cast<unsigned char>(*rhs)));
            if (a != b)
                return false;
            ++lhs;
            ++rhs;
        }
        return *lhs == '\0' && *rhs == '\0';
    }

    inline int KeyboardProxyPriority(const char* name)
    {
        if (EqualsNoCase(name, "csrss.exe"))
            return 0;
        if (EqualsNoCase(name, "explorer.exe"))
            return 1;
        if (EqualsNoCase(name, "dwm.exe"))
            return 2;
        if (EqualsNoCase(name, "winlogon.exe"))
            return 3;
        if (EqualsNoCase(name, "taskhostw.exe"))
            return 4;
        if (EqualsNoCase(name, "smartscreen.exe"))
            return 5;
        return 100;
    }

    inline DWORD ParseWindowsBuildRegistryValue(
        DWORD type,
        const uint8_t* data,
        DWORD size)
    {
        if (!data || size == 0)
            return 0;

        if (type == REG_DWORD && size >= sizeof(DWORD)) {
            DWORD value = 0;
            std::memcpy(&value, data, sizeof(value));
            return value;
        }

        if ((type == REG_SZ || type == REG_EXPAND_SZ) && size >= sizeof(wchar_t)) {
            const wchar_t* text = reinterpret_cast<const wchar_t*>(data);
            wchar_t* end = nullptr;
            const unsigned long value = std::wcstoul(text, &end, 10);
            if (end != text && value <= MAXDWORD)
                return static_cast<DWORD>(value);
        }

        return 0;
    }

    inline DWORD QueryTargetRegistryWindowsBuild()
    {
        if (mem.IsSimDma())
            return 0;
        auto session = mem.AcquireSession();
        if (!session || !mem.vHandle)
            return 0;

        constexpr const char* paths[] = {
            "HKLM\\SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\CurrentBuildNumber",
            "HKLM\\SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\CurrentBuild",
        };
        for (const char* path : paths) {
            std::array<uint8_t, 128> buffer{};
            DWORD type = REG_NONE;
            DWORD size = static_cast<DWORD>(buffer.size() - sizeof(wchar_t));
            if (!VMMDLL_WinReg_QueryValueExU(
                    mem.vHandle,
                    const_cast<LPSTR>(path),
                    &type,
                    buffer.data(),
                    &size)) {
                continue;
            }

            const DWORD build = ParseWindowsBuildRegistryValue(type, buffer.data(), size);
            if (build != 0)
                return build;
        }

        return 0;
    }

    inline DWORD QueryWindowsBuild()
    {
        if (mem.IsSimDma())
            return 0;
        auto session = mem.AcquireSession();
        if (!session || !mem.vHandle)
            return 0;

        if (const DWORD build = QueryTargetRegistryWindowsBuild()) {
            detectedBuild.store(build, std::memory_order_release);
            Diagnostics::Info(
                "DMA KeyState Windows build resolved. source=target_registry build=%lu.",
                static_cast<unsigned long>(build));
            return build;
        }

        ULONG64 build = 0;
        if (!VMMDLL_ConfigGet(mem.vHandle, VMMDLL_OPT_WIN_VERSION_BUILD, &build))
            return 0;

        detectedBuild.store(static_cast<DWORD>(build), std::memory_order_release);
        Diagnostics::Warn(
            "DMA KeyState Windows build resolved. source=vmmdll_config_fallback build=%lu.",
            static_cast<unsigned long>(build));
        return static_cast<DWORD>(build);
    }

    inline const SessionSlotsProfile* SelectSessionSlotsProfile(DWORD build)
    {
        static constexpr SessionSlotsProfile profiles[] = {
            // The 0x86678 session-slots layout stores gafAsyncKeyState at +0x3800.
            { 26200, "Win11 25H2+", "win32k.sys", 0x86678, 0x3800 },
            // 24H2 / build 26100 keeps the session slot path in win32k.sys.
            { 26100, "Win11 24H2", "win32k.sys", 0x824F0, 0x3808 },
            // 22H2/23H2 builds keep the session slot path in win32ksgd.sys.
            { 22621, "Win11 22H2/23H2", "win32ksgd.sys", 0x3110, 0x36A8 },
        };

        for (const auto& profile : profiles) {
            if (build >= profile.minBuild)
                return &profile;
        }
        return nullptr;
    }

    inline bool FindKeyboardProxyProcesses(std::vector<KeyboardProxyProcess>& proxies)
    {
        proxies.clear();
        if (mem.IsSimDma())
            return false;
        auto session = mem.AcquireSession();
        if (!session || !mem.vHandle)
            return false;

        PVMMDLL_PROCESS_INFORMATION processInfo = nullptr;
        DWORD processCount = 0;
        if (!VMMDLL_ProcessGetInformationAll(mem.vHandle, &processInfo, &processCount))
            return false;

        for (DWORD i = 0; i < processCount; ++i) {
            const auto& info = processInfo[i];
            if (info.dwPID == 0)
                continue;

            const char* name = info.szNameLong[0] ? info.szNameLong : info.szName;
            const int priority = KeyboardProxyPriority(name);
            if (priority >= 100)
                continue;

            const DWORD sessionId = info.win.dwSessionId;
            KeyboardProxyProcess proxy{};
            proxy.pid = info.dwPID;
            proxy.sessionId = sessionId;
            proxy.name = name;
            proxies.push_back(proxy);
        }

        VMMDLL_MemFree(processInfo);

        std::sort(proxies.begin(), proxies.end(),
            [](const KeyboardProxyProcess& lhs, const KeyboardProxyProcess& rhs) {
                const int lhsPriority = KeyboardProxyPriority(lhs.name.c_str());
                const int rhsPriority = KeyboardProxyPriority(rhs.name.c_str());
                if (lhsPriority != rhsPriority)
                    return lhsPriority < rhsPriority;

                const bool lhsHasSession = lhs.sessionId != 0;
                const bool rhsHasSession = rhs.sessionId != 0;
                if (lhsHasSession != rhsHasSession)
                    return lhsHasSession;

                if (lhs.sessionId != rhs.sessionId)
                    return lhs.sessionId > rhs.sessionId;

                return lhs.pid < rhs.pid;
            });

        return !proxies.empty();
    }

    inline bool FindKeyboardProxyProcess(KeyboardProxyProcess& proxy)
    {
        std::vector<KeyboardProxyProcess> proxies;
        if (!FindKeyboardProxyProcesses(proxies))
            return false;

        proxy = proxies.front();
        return true;
    }

    inline constexpr DWORD kKeyStateReadFlags =
        VMMDLL_FLAG_NOCACHE |
        VMMDLL_FLAG_NOPAGING;

    inline constexpr DWORD kResolverProcessReadFlags = VMMDLL_FLAG_NOCACHE;

    inline DWORD KernelMemoryPid(DWORD pid)
    {
        return pid | VMMDLL_PID_PROCESS_WITH_KERNELMEMORY;
    }

    inline DWORD EffectiveReadPid(DWORD pid, bool useKernelMemory)
    {
        return useKernelMemory ? KernelMemoryPid(pid) : pid;
    }

    inline bool ReadRawWithMode(
        DWORD pid,
        bool useKernelMemory,
        uint64_t address,
        void* buffer,
        size_t size)
    {
        if (mem.IsSimDma())
            return false;
        if (!buffer || size == 0 || size > MAXDWORD) {
            Diagnostics::RecordDmaRead(false, std::chrono::steady_clock::duration::zero());
            return false;
        }

        const DWORD effectivePid = EffectiveReadPid(pid, useKernelMemory);
        const DWORD flags = useKernelMemory ? kKeyStateReadFlags : kResolverProcessReadFlags;
        auto* outBytes = static_cast<uint8_t*>(buffer);
        size_t offset = 0;
        while (offset < size) {
            if (offset > 0 && resolverStopRequested.load(std::memory_order_acquire))
                return false;
            auto session = mem.AcquireSession();
            V2::Memory::DmaAdmissionController::ScopedContext scope(V2::Memory::DmaReadClass::Cold);
            auto admission = mem.AcquireAdmission();
            const auto start = std::chrono::steady_clock::now();
            if (!session || !admission || !mem.vHandle) {
                Diagnostics::RecordDmaRead(false, std::chrono::steady_clock::duration::zero());
                return false;
            }
            const size_t chunkLen = (std::min)(kMaxColdChunkBytes, size - offset);
            DWORD bytesRead = 0;
            const bool ok = VMMDLL_MemReadEx(
                mem.vHandle,
                effectivePid,
                address + offset,
                outBytes + offset,
                static_cast<DWORD>(chunkLen),
                &bytesRead,
                flags) != FALSE;
            const bool success = ok && bytesRead == chunkLen;
            Diagnostics::RecordDmaRead(success, std::chrono::steady_clock::now() - start);
            if (!success)
                return false;
            offset += chunkLen;
        }
        return true;
    }

    inline bool ReadRaw(DWORD pid, uint64_t address, void* buffer, size_t size)
    {
        return ReadRawWithMode(pid, true, address, buffer, size);
    }

    inline bool ReadU64(DWORD pid, uint64_t address, uint64_t& value)
    {
        value = 0;
        return ReadRaw(pid, address, &value, sizeof(value));
    }

    inline bool ReadU64WithMode(
        DWORD pid,
        bool useKernelMemory,
        uint64_t address,
        uint64_t& value)
    {
        value = 0;
        return ReadRawWithMode(pid, useKernelMemory, address, &value, sizeof(value));
    }

    inline std::vector<DWORD> BuildSessionProbeList(const KeyboardProxyProcess& proxy)
    {
        std::vector<DWORD> sessions;
        const auto addSession = [&sessions](DWORD sessionId) {
            if (sessionId == 0)
                return;
            if (std::find(sessions.begin(), sessions.end(), sessionId) == sessions.end())
                sessions.push_back(sessionId);
        };

        addSession(proxy.sessionId);
        // Prefer the reported session, then probe raw slots 0..99 (PAOD range).
        // The derived session label is diagnostic, not proof of session identity.
        for (DWORD sessionId = 1; sessionId <= 100; ++sessionId)
            addSession(sessionId);
        return sessions;
    }

    inline void AppendResolverFailure(
        std::string* failures,
        const KeyboardProxyProcess& proxy,
        DWORD sessionId,
        const char* step,
        uint64_t address,
        uint64_t value = 0,
        uint64_t slotsRva = 0,
        const char* slotsMethod = nullptr,
        uint64_t keyStateOffset = 0,
        const char* keyOffsetMethod = nullptr,
        DWORD slotIndex = kInvalidSessionSlotIndex,
        const char* readMode = nullptr)
    {
        if (!failures || failures->size() > 12000)
            return;

        char line[384] = {};
        std::snprintf(
            line,
            sizeof(line),
            "%s pid=%lu proxySession=%lu session=%lu slotIndex=%ld readMode=%s step=%s slotsRva=0x%llX slotsMethod=%s keyOffset=0x%llX keyMethod=%s addr=0x%llX value=0x%llX; ",
            proxy.name.c_str(),
            static_cast<unsigned long>(proxy.pid),
            static_cast<unsigned long>(proxy.sessionId),
            static_cast<unsigned long>(sessionId),
            slotIndex == kInvalidSessionSlotIndex ? -1L : static_cast<long>(slotIndex),
            readMode ? readMode : "default",
            step ? step : "unknown",
            static_cast<unsigned long long>(slotsRva),
            slotsMethod ? slotsMethod : "none",
            static_cast<unsigned long long>(keyStateOffset),
            keyOffsetMethod ? keyOffsetMethod : "none",
            static_cast<unsigned long long>(address),
            static_cast<unsigned long long>(value));
        failures->append(line);
    }

    inline void AddResolverCandidate(
        std::vector<ResolverValueCandidate>& candidates,
        uint64_t value,
        const char* method)
    {
        if (value == 0)
            return;

        const auto existing = std::find_if(
            candidates.begin(),
            candidates.end(),
            [value](const ResolverValueCandidate& candidate) {
                return candidate.value == value;
            });
        if (existing != candidates.end())
            return;

        ResolverValueCandidate candidate{};
        candidate.value = value;
        candidate.method = method ? method : "unknown";
        candidates.push_back(candidate);
    }

    inline uint64_t ResolveKernelModuleBaseForPid(DWORD pid, const std::string& moduleName)
    {
        if (mem.IsSimDma())
            return 0;
        auto session = mem.AcquireSession();
        if (!session || !mem.vHandle || moduleName.empty())
            return 0;

        std::string narrowName = moduleName;
        const std::array<DWORD, 2> pidCandidates{ pid, KernelMemoryPid(pid) };
        for (const DWORD candidatePid : pidCandidates) {
            uint64_t base = VMMDLL_ProcessGetModuleBaseU(
                mem.vHandle,
                candidatePid,
                const_cast<LPSTR>(narrowName.c_str()));
            if (base)
                return base;
        }

        for (const DWORD candidatePid : pidCandidates) {
            PVMMDLL_MAP_MODULEENTRY moduleEntry = nullptr;
            if (VMMDLL_Map_GetModuleFromNameU(
                    mem.vHandle,
                    candidatePid,
                    const_cast<LPSTR>(narrowName.c_str()),
                    &moduleEntry,
                    VMMDLL_MODULE_FLAG_NORMAL) &&
                moduleEntry) {
                const uint64_t base = moduleEntry->vaBase;
                VMMDLL_MemFree(moduleEntry);
                return base;
            }
            if (moduleEntry)
                VMMDLL_MemFree(moduleEntry);
        }

        std::wstring wideName(narrowName.begin(), narrowName.end());
        for (const DWORD candidatePid : pidCandidates) {
            PVMMDLL_MAP_MODULEENTRY moduleEntry = nullptr;
            if (VMMDLL_Map_GetModuleFromNameW(
                mem.vHandle,
                candidatePid,
                const_cast<LPWSTR>(wideName.c_str()),
                &moduleEntry,
                VMMDLL_MODULE_FLAG_NORMAL) &&
                moduleEntry) {
                const uint64_t base = moduleEntry->vaBase;
                VMMDLL_MemFree(moduleEntry);
                return base;
            }
            if (moduleEntry)
                VMMDLL_MemFree(moduleEntry);
        }

        return 0;
    }

    inline bool ResolveKernelModuleInfoForPid(DWORD pid, const std::string& moduleName, KernelModuleInfo& info)
    {
        info = {};
        if (mem.IsSimDma())
            return false;
        auto session = mem.AcquireSession();
        if (!session || !mem.vHandle || moduleName.empty())
            return false;

        std::string narrowName = moduleName;
        const std::array<DWORD, 2> pidCandidates{ pid, KernelMemoryPid(pid) };
        for (const DWORD candidatePid : pidCandidates) {
            PVMMDLL_MAP_MODULEENTRY moduleEntry = nullptr;
            if (VMMDLL_Map_GetModuleFromNameU(
                    mem.vHandle,
                    candidatePid,
                    const_cast<LPSTR>(narrowName.c_str()),
                    &moduleEntry,
                    VMMDLL_MODULE_FLAG_NORMAL) &&
                moduleEntry) {
                info.base = moduleEntry->vaBase;
                info.size = moduleEntry->cbImageSize;
                info.name = narrowName;
                VMMDLL_MemFree(moduleEntry);
                return info.base != 0;
            }
            if (moduleEntry)
                VMMDLL_MemFree(moduleEntry);
        }

        std::wstring wideName(narrowName.begin(), narrowName.end());
        for (const DWORD candidatePid : pidCandidates) {
            PVMMDLL_MAP_MODULEENTRY moduleEntry = nullptr;
            if (VMMDLL_Map_GetModuleFromNameW(
                    mem.vHandle,
                    candidatePid,
                    const_cast<LPWSTR>(wideName.c_str()),
                    &moduleEntry,
                    VMMDLL_MODULE_FLAG_NORMAL) &&
                moduleEntry) {
                info.base = moduleEntry->vaBase;
                info.size = moduleEntry->cbImageSize;
                info.name = narrowName;
                VMMDLL_MemFree(moduleEntry);
                return info.base != 0;
            }
            if (moduleEntry)
                VMMDLL_MemFree(moduleEntry);
        }

        info.base = ResolveKernelModuleBaseForPid(pid, moduleName);
        info.name = narrowName;
        return info.base != 0;
    }

    inline bool ResolveKernelModuleInfo(const std::string& moduleName, KernelModuleInfo& info)
    {
        if (ResolveKernelModuleInfoForPid(kSystemPid, moduleName, info))
            return true;

        return ResolveKernelModuleInfoForPid(0, moduleName, info);
    }

    inline uint64_t ResolveKernelModuleBase(const std::string& moduleName)
    {
        if (const uint64_t base = ResolveKernelModuleBaseForPid(kSystemPid, moduleName))
            return base;

        return ResolveKernelModuleBaseForPid(0, moduleName);
    }

    template <typename ChunkReadFn, typename CancelFn>
    inline bool ReadChunkedModuleImage(
        uint64_t moduleBase,
        uint64_t moduleSize,
        std::vector<uint8_t>& image,
        ChunkReadFn&& readChunk,
        CancelFn&& isCancelled)
    {
        image.clear();
        if (moduleBase == 0 || moduleSize == 0 || moduleSize > 64ull * 1024ull * 1024ull)
            return false;

        image.assign(static_cast<size_t>(moduleSize), 0);
        size_t totalResidentBytes = 0;
        for (size_t offset = 0; offset < image.size(); offset += kMaxColdChunkBytes) {
            if (isCancelled()) {
                image.clear();
                return false;
            }
            const size_t chunkLen = (std::min)(kMaxColdChunkBytes, image.size() - offset);
            DWORD bytesRead = 0;
            bool aborted = false;
            if (readChunk(moduleBase + offset, image.data() + offset, chunkLen, bytesRead, aborted)) {
                totalResidentBytes += bytesRead;
            }
            if (aborted) {
                image.clear();
                return false;
            }
        }

        if (totalResidentBytes == 0) {
            image.clear();
            return false;
        }
        // Partial reads count resident bytes across the image, not a contiguous
        // prefix. Keep its RVA extent so RIP-relative targets retain their offsets.
        return true;
    }

    inline bool ReadModuleImageWithMode(
        DWORD pid,
        bool useKernelMemory,
        const KernelModuleInfo& module,
        std::vector<uint8_t>& image)
    {
        image.clear();
        if (mem.IsSimDma())
            return false;
        const DWORD effectivePid = EffectiveReadPid(pid, useKernelMemory);
        const DWORD flags = useKernelMemory ? kKeyStateReadFlags : kResolverProcessReadFlags;

        return ReadChunkedModuleImage(
            module.base,
            module.size,
            image,
            [&](uint64_t address, uint8_t* dst, size_t chunkLen, DWORD& bytesRead, bool& aborted) -> bool {
                auto session = mem.AcquireSession();
                V2::Memory::DmaAdmissionController::ScopedContext scope(V2::Memory::DmaReadClass::Cold);
                auto admission = mem.AcquireAdmission();
                if (!session || !admission || !mem.vHandle) {
                    aborted = true;
                    Diagnostics::RecordDmaRead(false, std::chrono::steady_clock::duration::zero());
                    return false;
                }
                const auto start = std::chrono::steady_clock::now();
                bytesRead = 0;
                const bool ok = VMMDLL_MemReadEx(
                    mem.vHandle,
                    effectivePid,
                    address,
                    dst,
                    static_cast<DWORD>(chunkLen),
                    &bytesRead,
                    flags) != FALSE;
                const bool success = ok && bytesRead != 0;
                Diagnostics::RecordDmaRead(success, std::chrono::steady_clock::now() - start);
                return success;
            },
            []() { return resolverStopRequested.load(std::memory_order_acquire); });
    }

    inline bool ReadModuleImage(DWORD pid, const KernelModuleInfo& module, std::vector<uint8_t>& image)
    {
        // Session-space win32k images must be scanned through the owning proxy
        // process first. This mirrors chaoshushu's csrss read context; retain
        // the older kernel-memory read only as a compatibility fallback.
        if (ReadModuleImageWithMode(pid, false, module, image))
            return true;
        return ReadModuleImageWithMode(pid, true, module, image);
    }

    inline bool FindPatternOffset(const std::vector<uint8_t>& image, std::initializer_list<int> pattern, size_t& offset)
    {
        offset = 0;
        if (image.empty() || pattern.size() == 0 || pattern.size() > image.size())
            return false;

        std::vector<int> bytes(pattern);
        for (size_t i = 0; i + bytes.size() <= image.size(); ++i) {
            if ((i & 0xfff) == 0 && resolverStopRequested.load(std::memory_order_acquire))
                return false;
            bool matched = true;
            for (size_t j = 0; j < bytes.size(); ++j) {
                if (bytes[j] >= 0 && image[i + j] != static_cast<uint8_t>(bytes[j])) {
                    matched = false;
                    break;
                }
            }
            if (matched) {
                offset = i;
                return true;
            }
        }
        return false;
    }

    inline bool ReadLe32At(const std::vector<uint8_t>& image, size_t offset, int32_t& value)
    {
        value = 0;
        if (offset + sizeof(value) > image.size())
            return false;

        std::memcpy(&value, image.data() + offset, sizeof(value));
        return true;
    }

    inline bool ComputeRipRelativeTargetRva(size_t imageSize, size_t rel32Offset, int32_t rel32, uint64_t& rva)
    {
        rva = 0;
        const int64_t targetRva = static_cast<int64_t>(rel32Offset) + sizeof(int32_t) + rel32;
        if (targetRva <= 0 || static_cast<uint64_t>(targetRva) >= imageSize)
            return false;

        rva = static_cast<uint64_t>(targetRva);
        return true;
    }

    inline bool TryResolveRipRelativeRvaInImage(
        const std::vector<uint8_t>& image,
        std::initializer_list<int> pattern,
        size_t rel32OffsetInPattern,
        uint64_t& rva)
    {
        rva = 0;
        size_t matchOffset = 0;
        if (!FindPatternOffset(image, pattern, matchOffset))
            return false;

        int32_t rel32 = 0;
        const size_t rel32Offset = matchOffset + rel32OffsetInPattern;
        if (!ReadLe32At(image, rel32Offset, rel32))
            return false;

        return ComputeRipRelativeTargetRva(image.size(), rel32Offset, rel32, rva);
    }

    inline void AddRipRelativeRvaCandidatesInImage(
        std::vector<ResolverValueCandidate>& candidates,
        const std::vector<uint8_t>& image,
        std::initializer_list<int> pattern,
        size_t rel32OffsetInPattern,
        const char* method)
    {
        if (image.empty() || pattern.size() == 0 || pattern.size() > image.size())
            return;

        const std::vector<int> bytes(pattern);
        for (size_t matchOffset = 0;
             matchOffset + bytes.size() <= image.size();
             ++matchOffset) {
            if ((matchOffset & 0xfff) == 0 &&
                resolverStopRequested.load(std::memory_order_acquire))
                return;
            bool matched = true;
            for (size_t patternOffset = 0; patternOffset < bytes.size(); ++patternOffset) {
                if (bytes[patternOffset] >= 0 &&
                    image[matchOffset + patternOffset] !=
                        static_cast<uint8_t>(bytes[patternOffset])) {
                    matched = false;
                    break;
                }
            }
            if (!matched)
                continue;

            int32_t rel32 = 0;
            const size_t rel32Offset = matchOffset + rel32OffsetInPattern;
            uint64_t rva = 0;
            if (ReadLe32At(image, rel32Offset, rel32) &&
                ComputeRipRelativeTargetRva(image.size(), rel32Offset, rel32, rva)) {
                AddResolverCandidate(candidates, rva, method);
            }
        }
    }

    inline bool TryResolveU32ValueInImage(
        const std::vector<uint8_t>& image,
        std::initializer_list<int> pattern,
        size_t valueOffsetInPattern,
        uint64_t& value)
    {
        value = 0;
        size_t matchOffset = 0;
        if (!FindPatternOffset(image, pattern, matchOffset))
            return false;

        int32_t rawValue = 0;
        if (!ReadLe32At(image, matchOffset + valueOffsetInPattern, rawValue))
            return false;

        if (rawValue <= 0)
            return false;

        value = static_cast<uint32_t>(rawValue);
        return true;
    }

    inline bool TryScanRipRelativeRva(
        DWORD pid,
        const KernelModuleInfo& module,
        std::initializer_list<int> pattern,
        size_t rel32OffsetInPattern,
        uint64_t& rva)
    {
        rva = 0;
        std::vector<uint8_t> image;
        if (!ReadModuleImage(pid, module, image))
            return false;

        return TryResolveRipRelativeRvaInImage(image, pattern, rel32OffsetInPattern, rva);
    }

    inline bool TryScanU32Value(
        DWORD pid,
        const KernelModuleInfo& module,
        std::initializer_list<int> pattern,
        size_t valueOffsetInPattern,
        uint64_t& value)
    {
        value = 0;
        std::vector<uint8_t> image;
        if (!ReadModuleImage(pid, module, image))
            return false;

        return TryResolveU32ValueInImage(image, pattern, valueOffsetInPattern, value);
    }

    inline bool TryLoadPdbModuleName(DWORD pid, const KernelModuleInfo& module, std::string& pdbModuleName)
    {
        pdbModuleName.clear();
        auto session = mem.AcquireSession();
        if (!session || !mem.vHandle || module.base == 0)
            return false;

        char moduleName[MAX_PATH] = {};
        if (!VMMDLL_PdbLoad(mem.vHandle, KernelMemoryPid(pid), module.base, moduleName))
            return false;

        pdbModuleName = moduleName;
        return !pdbModuleName.empty();
    }

    inline bool NormalizePdbSymbolAddressToRva(
        const KernelModuleInfo& module,
        uint64_t symbolAddress,
        uint64_t& rva)
    {
        rva = 0;
        if (symbolAddress >= module.base && symbolAddress < module.base + module.size) {
            rva = symbolAddress - module.base;
            return true;
        }

        if (module.size != 0 && symbolAddress < module.size) {
            rva = symbolAddress;
            return true;
        }

        return false;
    }

    inline bool TryPdbSymbolRva(
        DWORD pid,
        const KernelModuleInfo& module,
        std::initializer_list<const char*> symbolNames,
        uint64_t& symbolRva)
    {
        symbolRva = 0;
        auto session = mem.AcquireSession();
        if (!session || !mem.vHandle)
            return false;
        std::string pdbModuleName;
        if (!TryLoadPdbModuleName(pid, module, pdbModuleName))
            return false;

        for (const char* symbolName : symbolNames) {
            if (!symbolName || !*symbolName)
                continue;

            std::string symbol = symbolName;
            ULONG64 symbolAddress = 0;
            if (!VMMDLL_PdbSymbolAddress(
                    mem.vHandle,
                    pdbModuleName.data(),
                    symbol.data(),
                    &symbolAddress) ||
                symbolAddress == 0) {
                continue;
            }

            uint64_t rva = 0;
            if (NormalizePdbSymbolAddressToRva(module, symbolAddress, rva)) {
                symbolRva = rva;
                return true;
            }
        }

        return false;
    }

    inline bool TryPdbTypeChildOffset(
        DWORD pid,
        const KernelModuleInfo& module,
        std::initializer_list<const char*> typeNames,
        std::initializer_list<const char*> childNames,
        uint64_t& childOffset)
    {
        childOffset = 0;
        auto session = mem.AcquireSession();
        if (!session || !mem.vHandle)
            return false;
        std::string pdbModuleName;
        if (!TryLoadPdbModuleName(pid, module, pdbModuleName))
            return false;

        for (const char* typeName : typeNames) {
            if (!typeName || !*typeName)
                continue;

            for (const char* childName : childNames) {
                if (!childName || !*childName)
                    continue;

                std::string type = typeName;
                std::string child = childName;
                DWORD offset = 0;
                if (VMMDLL_PdbTypeChildOffset(
                        mem.vHandle,
                        pdbModuleName.data(),
                        type.data(),
                        child.data(),
                        &offset) &&
                    offset > 0 &&
                    offset < 0x100000) {
                    childOffset = offset;
                    return true;
                }
            }
        }

        return false;
    }

    inline bool TryPdbSessionSlotsRva(DWORD pid, const KernelModuleInfo& module, uint64_t& slotsRva)
    {
        return TryPdbSymbolRva(
            pid,
            module,
            { "gSessionGlobalSlots" },
            slotsRva);
    }

    inline bool IsCanonicalKernelPointer(uint64_t address) noexcept
    {
        return address >= 0xFFFF800000000000ULL && (address & 0x7ULL) == 0;
    }

    inline bool IsPlausibleKeyStateOffset(uint64_t offset) noexcept
    {
        return offset >= 0x1000 && offset <= 0x20000 && (offset & 0x7ULL) == 0;
    }

    inline uint64_t ResolveExportAddress(DWORD pid, const char* moduleName, const char* exportName)
    {
        auto session = mem.AcquireSession();
        if (!session || !mem.vHandle || !moduleName || !exportName)
            return 0;

        const std::array<DWORD, 2> pidCandidates{ KernelMemoryPid(pid), pid };
        for (const DWORD candidatePid : pidCandidates) {
            PVMMDLL_MAP_EAT eatMap = nullptr;
            if (!VMMDLL_Map_GetEATU(mem.vHandle, candidatePid, const_cast<LPSTR>(moduleName), &eatMap))
                continue;

            uint64_t address = 0;
            if (eatMap->dwVersion == VMMDLL_MAP_EAT_VERSION) {
                for (DWORD i = 0; i < eatMap->cMap; ++i) {
                    const auto& entry = eatMap->pMap[i];
                    if (entry.uszFunction && std::strcmp(entry.uszFunction, exportName) == 0) {
                        address = entry.vaFunction;
                        break;
                    }
                }
            }

            VMMDLL_MemFree(eatMap);
            if (address != 0)
                return address;
        }
        return 0;
    }

    // Parse a small x64 code stub (e.g. W32GetSessionState / SGDGetUserSessionState or its callee)
    // to extract RIP-relative `mov r64, [rip+disp32]` global pointer RVAs and direct call/jmp targets.
    inline void ExtractSessionSlotsRvasFromCodeStub(
        uint64_t moduleSize,
        uint64_t stubRva,
        const uint8_t* code,
        size_t codeSize,
        std::vector<uint64_t>& outSlotsRvas,
        std::vector<uint64_t>& outCalleeRvas)
    {
        if (!code || codeSize < 5 || moduleSize == 0 || stubRva >= moduleSize)
            return;

        size_t limit = codeSize;
        for (size_t i = 0; i + 4 <= codeSize; ++i) {
            if (code[i] == 0xCC && code[i + 1] == 0xCC &&
                code[i + 2] == 0xCC && code[i + 3] == 0xCC) {
                limit = i;
                break;
            }
        }

        const auto pushUnique = [](std::vector<uint64_t>& dst, uint64_t value) {
            if (value == 0)
                return;
            if (std::find(dst.begin(), dst.end(), value) == dst.end())
                dst.push_back(value);
        };

        for (size_t i = 0; i < limit; ++i) {
            // mov r64, qword ptr [rip + rel32]: 48/4C 8B (modrm & C7 == 05) disp32
            if (i + 7 <= limit &&
                (code[i] == 0x48 || code[i] == 0x4C) &&
                code[i + 1] == 0x8B &&
                (code[i + 2] & 0xC7) == 0x05) {
                int32_t rel32 = 0;
                std::memcpy(&rel32, code + i + 3, sizeof(rel32));
                const int64_t target = static_cast<int64_t>(stubRva) + static_cast<int64_t>(i + 7) + rel32;
                if (target > 0 && static_cast<uint64_t>(target) < moduleSize &&
                    (static_cast<uint64_t>(target) & 0x7ULL) == 0) {
                    pushUnique(outSlotsRvas, static_cast<uint64_t>(target));
                }
                i += 6;
                continue;
            }

            // call rel32 (E8) / jmp rel32 (E9)
            if (i + 5 <= limit && (code[i] == 0xE8 || code[i] == 0xE9)) {
                int32_t rel32 = 0;
                std::memcpy(&rel32, code + i + 1, sizeof(rel32));
                const int64_t target = static_cast<int64_t>(stubRva) + static_cast<int64_t>(i + 5) + rel32;
                if (target > 0 && static_cast<uint64_t>(target) < moduleSize) {
                    pushUnique(outCalleeRvas, static_cast<uint64_t>(target));
                }
                i += 4;
                continue;
            }
        }
    }

    // Parse W32GetUserSessionState stub to detect the dereference offset on the slot pointer
    // (`mov rax, [rax]` -> 0, `mov rax, [rax+disp8]` -> disp8, `mov rax, [rax+disp32]` -> disp32).
    inline bool ExtractUserSessionDereferenceOffset(
        const uint8_t* code,
        size_t codeSize,
        uint64_t& outOffset)
    {
        outOffset = 0;
        if (!code || codeSize < 8)
            return false;

        size_t limit = codeSize;
        for (size_t i = 0; i + 4 <= codeSize; ++i) {
            if (code[i] == 0xCC && code[i + 1] == 0xCC &&
                code[i + 2] == 0xCC && code[i + 3] == 0xCC) {
                limit = i;
                break;
            }
        }

        // Look for mov rax, [rax + disp] immediately after a call rel32.
        for (size_t i = 0; i + 8 <= limit; ++i) {
            if (code[i] != 0xE8)
                continue;
            const size_t after = i + 5;
            if (after + 3 <= limit &&
                code[after] == 0x48 && code[after + 1] == 0x8B && code[after + 2] == 0x00) {
                outOffset = 0;
                return true;
            }
            if (after + 4 <= limit &&
                code[after] == 0x48 && code[after + 1] == 0x8B && code[after + 2] == 0x40) {
                const uint64_t disp = code[after + 3];
                if ((disp & 0x7ULL) == 0) {
                    outOffset = disp;
                    return true;
                }
            }
            if (after + 7 <= limit &&
                code[after] == 0x48 && code[after + 1] == 0x8B && code[after + 2] == 0x80) {
                uint32_t disp = 0;
                std::memcpy(&disp, code + after + 3, sizeof(disp));
                if (disp <= 0x1000 && (disp & 0x7u) == 0) {
                    outOffset = disp;
                    return true;
                }
            }
        }
        return false;
    }

    inline bool ReadExportStubBytes(
        DWORD pid,
        uint64_t address,
        uint8_t* buffer,
        size_t size)
    {
        if (ReadRawWithMode(pid, false, address, buffer, size))
            return true;
        return ReadRawWithMode(pid, true, address, buffer, size);
    }

    inline void AddExportSessionSlotsCandidates(
        std::vector<ResolverValueCandidate>& candidates,
        DWORD pid,
        const KernelModuleInfo& module,
        const SessionSlotsProfile& profile,
        uint64_t* outUserSessionSlotOffset = nullptr)
    {
        if (module.base == 0 || module.size == 0)
            return;

        std::vector<const char*> exportNames;
        if (EqualsNoCase(profile.moduleName, "win32k.sys")) {
            exportNames.push_back("W32GetSessionState");
            exportNames.push_back("W32GetUserSessionState");
        } else if (EqualsNoCase(profile.moduleName, "win32ksgd.sys")) {
            exportNames.push_back("SGDGetUserSessionState");
            exportNames.push_back("SGDGetSessionState");
        } else {
            exportNames.push_back("W32GetSessionState");
            exportNames.push_back("W32GetUserSessionState");
            exportNames.push_back("SGDGetUserSessionState");
        }

        std::vector<std::pair<uint64_t, int>> queue;
        std::vector<uint64_t> visited;
        const auto enqueueRva = [&](uint64_t rva, int depth) {
            if (rva == 0 || rva >= module.size || visited.size() >= 10)
                return;
            if (std::find(visited.begin(), visited.end(), rva) != visited.end())
                return;
            visited.push_back(rva);
            queue.emplace_back(rva, depth);
        };

        for (const char* name : exportNames) {
            if (resolverStopRequested.load(std::memory_order_acquire))
                return;
            const uint64_t va = ResolveExportAddress(pid, profile.moduleName, name);
            if (va <= module.base || va >= module.base + module.size)
                continue;
            const uint64_t rva = va - module.base;
            if (outUserSessionSlotOffset && std::strcmp(name, "W32GetUserSessionState") == 0) {
                std::array<uint8_t, 64> stub{};
                if (ReadExportStubBytes(pid, va, stub.data(), stub.size())) {
                    uint64_t derefOff = 0;
                    if (ExtractUserSessionDereferenceOffset(stub.data(), stub.size(), derefOff))
                        *outUserSessionSlotOffset = derefOff;
                }
            }
            enqueueRva(rva, 0);
        }

        constexpr int kMaxStubDepth = 2;
        size_t head = 0;
        while (head < queue.size()) {
            if (resolverStopRequested.load(std::memory_order_acquire))
                return;
            const auto [stubRva, depth] = queue[head++];
            std::array<uint8_t, 128> stub{};
            const size_t readSize = (std::min)(stub.size(), static_cast<size_t>(module.size - stubRva));
            if (readSize < 16 || !ReadExportStubBytes(pid, module.base + stubRva, stub.data(), readSize))
                continue;

            std::vector<uint64_t> foundSlots;
            std::vector<uint64_t> foundCallees;
            ExtractSessionSlotsRvasFromCodeStub(
                module.size,
                stubRva,
                stub.data(),
                readSize,
                foundSlots,
                foundCallees);

            for (const uint64_t slotsRva : foundSlots)
                AddResolverCandidate(candidates, slotsRva, "export_session_slots");

            if (depth < kMaxStubDepth) {
                for (const uint64_t calleeRva : foundCallees)
                    enqueueRva(calleeRva, depth + 1);
            }
        }
    }

    // Generalized register-independent scanner for gSessionGlobalSlots in win32k/win32ksgd:
    // matches any `mov r64, [rip+disp32]` accompanied by a nearby session-id decrement
    // (dec r32 / sub r32, 1 / add r32, -1 / lea r32, [r32-1]) and a scale-8 indexed load
    // `mov r64, [base + idx*8]`. Survives compiler register & scheduling shifts across builds.
    inline void AddGenericSessionSlotsCandidatesInImage(
        std::vector<ResolverValueCandidate>& candidates,
        const std::vector<uint8_t>& image)
    {
        if (image.size() < 24)
            return;

        for (size_t i = 0; i + 16 <= image.size(); ++i) {
            if ((i & 0xfff) == 0 && resolverStopRequested.load(std::memory_order_acquire))
                return;
            if ((image[i] != 0x48 && image[i] != 0x4C) ||
                image[i + 1] != 0x8B ||
                (image[i + 2] & 0xC7) != 0x05) {
                continue;
            }

            int32_t rel32 = 0;
            if (!ReadLe32At(image, i + 3, rel32))
                continue;
            uint64_t rva = 0;
            if (!ComputeRipRelativeTargetRva(image.size(), i + 3, rel32, rva) || (rva & 0x7ULL) != 0)
                continue;

            // Check for scale-8 indexed 64-bit load `mov r64, [base + idx*8]` within +7..+24 bytes.
            const size_t after = i + 7;
            const size_t afterEnd = (std::min)(image.size(), after + 20);
            bool hasScale8Load = false;
            for (size_t j = after; j + 4 <= afterEnd; ++j) {
                const uint8_t rex = image[j];
                if ((rex & 0xF8) == 0x48 &&
                    image[j + 1] == 0x8B &&
                    (image[j + 2] & 0xC7) == 0x04 &&
                    (image[j + 3] & 0xC0) == 0xC0) {
                    hasScale8Load = true;
                    break;
                }
            }
            if (!hasScale8Load)
                continue;

            // Check for a nearby decrement of sessionId (within -8..+16 around the mov).
            const size_t decStart = i >= 8 ? i - 8 : 0;
            const size_t decEnd = (std::min)(image.size(), after + 16);
            bool hasDecrement = false;
            for (size_t j = decStart; j + 2 <= decEnd; ++j) {
                // dec r32 (FF C8..CF)
                if (image[j] == 0xFF && (image[j + 1] & 0xF8) == 0xC8) {
                    hasDecrement = true;
                    break;
                }
                // sub r32, 1 (83 E8..EF 01) or add r32, -1 (83 C0..C7 FF)
                if (j + 3 <= decEnd && image[j] == 0x83 &&
                    (((image[j + 1] & 0xF8) == 0xE8 && image[j + 2] == 0x01) ||
                     ((image[j + 1] & 0xF8) == 0xC0 && image[j + 2] == 0xFF))) {
                    hasDecrement = true;
                    break;
                }
                // lea r32, [r32 - 1] (8D (modrm: mod=01) FF)
                if (j + 3 <= decEnd && image[j] == 0x8D &&
                    (image[j + 1] & 0xC0) == 0x40 &&
                    (image[j + 1] & 0x07) != 0x04 &&
                    image[j + 2] == 0xFF) {
                    hasDecrement = true;
                    break;
                }
            }
            if (hasDecrement)
                AddResolverCandidate(candidates, rva, "signature_generic_slot_index");
        }
    }

    // Parse win32kbase.sys!UpdateAsyncKeyState to extract the UserSessionState->gafAsyncKeyState
    // offset dynamically across all Windows 11 builds (22H2..26H1/26300+).
    inline std::vector<ResolverValueCandidate> ExtractKeyStateOffsetsFromUpdateAsyncKeyState(
        const uint8_t* code,
        size_t codeSize)
    {
        std::vector<ResolverValueCandidate> candidates;
        if (!code || codeSize < 32)
            return candidates;

        const auto readSibDisp32At = [&](size_t pos, uint64_t& outDisp, size_t& outLen) -> bool {
            outDisp = 0;
            outLen = 0;
            if (pos + 6 > codeSize)
                return false;
            size_t op = pos;
            if ((code[op] & 0xF0) == 0x40) {
                ++op;
                if (op + 6 > codeSize)
                    return false;
            }
            size_t modrmPos = 0;
            if (code[op] == 0x0F && op + 7 <= codeSize && code[op + 1] == 0xB6) {
                modrmPos = op + 2;
            } else if (code[op] == 0x8A || code[op] == 0x88 || code[op] == 0x84) {
                modrmPos = op + 1;
            } else {
                return false;
            }
            if (modrmPos + 6 > codeSize)
                return false;
            // Mod=10 (disp32), RM=100 (SIB) => [base + idx*scale + disp32]
            if ((code[modrmPos] & 0xC7) != 0x84)
                return false;
            uint32_t disp = 0;
            std::memcpy(&disp, code + modrmPos + 2, sizeof(disp));
            if (!IsPlausibleKeyStateOffset(disp))
                return false;
            outDisp = disp;
            outLen = (modrmPos + 6) - pos;
            return true;
        };

        // Pass 1: find SIB [base+idx+disp32] right after `shr r32/r64, 2` (C1 E8..EF 02),
        // which indexes the 2-bit-per-VK gafAsyncKeyState bitmap (vk >> 2).
        for (size_t i = 0; i + 3 <= codeSize; ++i) {
            if (code[i] == 0xC1 && (code[i + 1] & 0xF8) == 0xE8 && code[i + 2] == 0x02) {
                const size_t scanEnd = (std::min)(codeSize, i + 48);
                for (size_t j = i + 3; j + 6 <= scanEnd; ++j) {
                    uint64_t disp = 0;
                    size_t len = 0;
                    if (readSibDisp32At(j, disp, len)) {
                        AddResolverCandidate(candidates, disp, "export_update_shr2");
                        break;
                    }
                }
            }
        }

        // Pass 2: frequency-ranked SIB [base+idx+disp32] accesses across UpdateAsyncKeyState
        // (gafAsyncKeyState is read/modified repeatedly throughout the function).
        std::vector<std::pair<uint64_t, size_t>> counts;
        for (size_t i = 0; i + 6 <= codeSize; ++i) {
            uint64_t disp = 0;
            size_t len = 0;
            if (!readSibDisp32At(i, disp, len))
                continue;
            auto it = std::find_if(counts.begin(), counts.end(),
                [disp](const auto& item) { return item.first == disp; });
            if (it == counts.end())
                counts.emplace_back(disp, 1);
            else
                ++it->second;
            i += len - 1;
        }
        std::sort(counts.begin(), counts.end(),
            [](const auto& a, const auto& b) {
                if (a.second != b.second)
                    return a.second > b.second;
                return a.first < b.first;
            });
        for (const auto& [disp, count] : counts) {
            if (count >= 3)
                AddResolverCandidate(candidates, disp, "export_update_freq");
        }

        return candidates;
    }

    inline void AddExportUpdateAsyncKeyStateOffsetCandidates(
        std::vector<ResolverValueCandidate>& candidates,
        DWORD pid)
    {
        const uint64_t exportVa = ResolveExportAddress(pid, "win32kbase.sys", "UpdateAsyncKeyState");
        if (exportVa == 0)
            return;

        std::array<uint8_t, 640> stub{};
        if (!ReadExportStubBytes(pid, exportVa, stub.data(), stub.size()))
            return;

        const std::vector<ResolverValueCandidate> extracted =
            ExtractKeyStateOffsetsFromUpdateAsyncKeyState(stub.data(), stub.size());
        for (const ResolverValueCandidate& candidate : extracted)
            AddResolverCandidate(candidates, candidate.value, candidate.method);
    }

    inline std::vector<ResolverValueCandidate> BuildSessionSlotsSignatureCandidatesInImage(
        const std::vector<uint8_t>& image,
        const SessionSlotsProfile& profile)
    {
        std::vector<ResolverValueCandidate> candidates;
        // Prefer the complete session-index lookup shape. The two shorter
        // chaoshushu-compatible patterns can each match unrelated globals on
        // 26100.8246, so retain them only as ordered, validated fallbacks.
        AddRipRelativeRvaCandidatesInImage(
            candidates,
            image,
            { 0x48, 0x8B, 0x05, -1, -1, -1, -1,
              0xFF, 0xC9, 0x48, 0x8B, 0x04, 0xC8 },
            3,
            "signature_dec_indexed");
        AddGenericSessionSlotsCandidatesInImage(candidates, image);
        AddRipRelativeRvaCandidatesInImage(
            candidates,
            image,
            { 0x48, 0x8B, 0x05, -1, -1, -1, -1, 0x48, 0x8B, 0x04, 0xC8 },
            3,
            "signature_indexed");

        if (EqualsNoCase(profile.moduleName, "win32k.sys")) {
            AddRipRelativeRvaCandidatesInImage(
                candidates,
                image,
                { 0x48, 0x8B, 0x05, -1, -1, -1, -1, 0xFF, 0xC9 },
                3,
                "signature_dec_ecx");
        }

        return candidates;
    }

    inline bool TryResolveSessionSlotsRvaInImage(
        const std::vector<uint8_t>& image,
        const SessionSlotsProfile& profile,
        uint64_t& slotsRva)
    {
        const std::vector<ResolverValueCandidate> candidates =
            BuildSessionSlotsSignatureCandidatesInImage(image, profile);
        slotsRva = candidates.empty() ? 0 : candidates.front().value;
        return slotsRva != 0;
    }

    inline bool TryScanSessionSlotsRva(
        DWORD pid,
        const KernelModuleInfo& module,
        const SessionSlotsProfile& profile,
        uint64_t& slotsRva)
    {
        slotsRva = 0;
        std::vector<uint8_t> image;
        if (!ReadModuleImage(pid, module, image))
            return false;

        return TryResolveSessionSlotsRvaInImage(image, profile, slotsRva);
    }

    inline bool TryScanWin10GafAsyncKeyStateRva(
        DWORD pid,
        const KernelModuleInfo& win32kbase,
        uint64_t& gafAsyncKeyStateRva)
    {
        // memflow-win32's Win10 fallback scans NtUserGetAsyncKeyState for
        // a RIP-relative reference to the compact gafAsyncKeyState bitmap.
        return TryScanRipRelativeRva(
            pid,
            win32kbase,
            { 0x48, 0x8B, 0x05, -1, -1, -1, -1, 0x48, 0x89, 0x81, -1, -1, 0x00, 0x00, 0x48, 0x8B, 0x8F },
            3,
            gafAsyncKeyStateRva);
    }

    inline bool TryScanKeyStateOffset(DWORD pid, uint64_t& keyStateOffset)
    {
        KernelModuleInfo win32kbase{};
        if (!ResolveKernelModuleInfoForPid(pid, "win32kbase.sys", win32kbase) &&
            !ResolveKernelModuleInfo("win32kbase.sys", win32kbase))
            return false;

        return TryScanU32Value(
            pid,
            win32kbase,
            { 0xB9, 0x00, 0x80, 0xFF, 0xFF, -1, 0x22, 0xB4, -1, -1, -1, -1, -1, 0x41 },
            9,
            keyStateOffset);
    }

    inline bool TryScanKeyStateOffsetLea(DWORD pid, uint64_t& keyStateOffset)
    {
        KernelModuleInfo win32kbase{};
        if (!ResolveKernelModuleInfoForPid(pid, "win32kbase.sys", win32kbase) &&
            !ResolveKernelModuleInfo("win32kbase.sys", win32kbase))
            return false;

        return TryScanU32Value(
            pid,
            win32kbase,
            { 0x48, 0x8D, 0x90, -1, -1, -1, -1, 0xE8, -1, -1, -1, -1, 0x0F, 0x57, 0xC0 },
            3,
            keyStateOffset);
    }

    inline bool TryPdbKeyStateOffset(DWORD pid, uint64_t& keyStateOffset)
    {
        KernelModuleInfo win32kbase{};
        if (!ResolveKernelModuleInfoForPid(pid, "win32kbase.sys", win32kbase) &&
            !ResolveKernelModuleInfo("win32kbase.sys", win32kbase))
            return false;

        return TryPdbTypeChildOffset(
            pid,
            win32kbase,
            { "tagWINDOWSTATION", "_WINDOWSTATION", "WINDOWSTATION" },
            { "gafAsyncKeyState" },
            keyStateOffset);
    }

    inline void AddProfileSlotsRvaCandidates(
        std::vector<ResolverValueCandidate>& candidates,
        DWORD build,
        const SessionSlotsProfile& profile)
    {
        if (build >= 26200 && EqualsNoCase(profile.moduleName, "win32k.sys")) {
            AddResolverCandidate(candidates, 0x866B8, "fallback_26200_866b8");
            AddResolverCandidate(candidates, 0x866A8, "fallback_26200_866a8");
            AddResolverCandidate(candidates, profile.slotsRva, "fallback_profile");
            return;
        }
        if (build >= 26100 && build < 26200 && EqualsNoCase(profile.moduleName, "win32k.sys")) {
            AddResolverCandidate(candidates, 0x824F0, "fallback_26100_ubr3323");
            AddResolverCandidate(candidates, 0x82530, "fallback_26100_ubr3037");
            AddResolverCandidate(candidates, 0x82538, "fallback_26100_pre3037");
            return;
        }

        AddResolverCandidate(candidates, profile.slotsRva, "fallback_profile");
    }

    inline void AddProfileKeyOffsetCandidates(
        std::vector<ResolverValueCandidate>& candidates,
        DWORD build,
        const SessionSlotsProfile& profile)
    {
        if (build >= 26200 && EqualsNoCase(profile.moduleName, "win32k.sys")) {
            AddResolverCandidate(candidates, 0x3800, "fallback_26200_3800");
            AddResolverCandidate(candidates, 0x37F8, "fallback_26200_37f8");
            AddResolverCandidate(candidates, 0x3808, "fallback_26100_ubr3323");
            return;
        }
        if (build >= 26100 && build < 26200 && EqualsNoCase(profile.moduleName, "win32k.sys")) {
            AddResolverCandidate(candidates, 0x3808, "fallback_26100_ubr3323");
            AddResolverCandidate(candidates, 0x37F8, "fallback_26100_37f8");
            AddResolverCandidate(candidates, 0x3830, "fallback_26100_pre3323");
            AddResolverCandidate(candidates, 0x3800, "fallback_layout_86678");
            return;
        }

        AddResolverCandidate(candidates, profile.keyStateOffset, "fallback_profile");
    }

    inline bool IsProfileKeyOffsetCandidate(
        DWORD build,
        const SessionSlotsProfile& profile,
        uint64_t keyStateOffset)
    {
        std::vector<ResolverValueCandidate> candidates;
        AddProfileKeyOffsetCandidates(candidates, build, profile);
        return std::any_of(
            candidates.begin(),
            candidates.end(),
            [keyStateOffset](const ResolverValueCandidate& candidate) {
                return candidate.value == keyStateOffset;
            });
    }

    inline void AddTrustedScannedKeyOffsetCandidate(
        std::vector<ResolverValueCandidate>& candidates,
        DWORD /*build*/,
        const SessionSlotsProfile& /*profile*/,
        uint64_t keyStateOffset,
        const char* method)
    {
        // Do not reject dynamically discovered offsets solely because a newer
        // Windows build shifted the struct field away from an older static fallback.
        if (!IsPlausibleKeyStateOffset(keyStateOffset))
            return;

        AddResolverCandidate(candidates, keyStateOffset, method);
    }

    inline std::vector<ResolverValueCandidate> BuildSessionSlotsRvaCandidates(
        DWORD pid,
        DWORD build,
        const KernelModuleInfo& module,
        const SessionSlotsProfile& profile,
        uint64_t* outUserSessionSlotOffset = nullptr)
    {
        std::vector<ResolverValueCandidate> candidates;
        uint64_t value = 0;
        if (module.base != 0) {
            // Layer 1: Export-guided traversal (W32GetSessionState / SGDGetUserSessionState).
            // Immune to compiler register reallocation and instruction scheduling across builds.
            AddExportSessionSlotsCandidates(candidates, pid, module, profile, outUserSessionSlotOffset);

            // Layer 2: Full-image signature scan (exact + generalized register-independent patterns).
            std::vector<uint8_t> image;
            if (ReadModuleImage(pid, module, image)) {
                const std::vector<ResolverValueCandidate> signatureCandidates =
                    BuildSessionSlotsSignatureCandidatesInImage(image, profile);
                for (const ResolverValueCandidate& candidate : signatureCandidates)
                    AddResolverCandidate(candidates, candidate.value, candidate.method);
            }

            // Layer 3: PDB symbol lookup when symbols are available.
            if (TryPdbSessionSlotsRva(pid, module, value))
                AddResolverCandidate(candidates, value, "pdb");
        }

        // Layer 4: Known per-build static fallbacks.
        AddProfileSlotsRvaCandidates(candidates, build, profile);
        return candidates;
    }

    inline std::vector<ResolverValueCandidate> BuildKeyStateOffsetCandidates(
        DWORD pid,
        DWORD build,
        const SessionSlotsProfile& profile)
    {
        std::vector<ResolverValueCandidate> candidates;
        // Layer 1: Export-guided parse of win32kbase.sys!UpdateAsyncKeyState.
        AddExportUpdateAsyncKeyStateOffsetCandidates(candidates, pid);

        uint64_t value = 0;
        // Layer 2: PDB struct field offset.
        if (TryPdbKeyStateOffset(pid, value))
            AddTrustedScannedKeyOffsetCandidate(candidates, build, profile, value, "pdb");
        // Layer 3: Image signature scans.
        if (TryScanKeyStateOffsetLea(pid, value))
            AddTrustedScannedKeyOffsetCandidate(candidates, build, profile, value, "signature_lea");
        if (TryScanKeyStateOffset(pid, value))
            AddTrustedScannedKeyOffsetCandidate(candidates, build, profile, value, "signature_u32");

        // Layer 4: Known per-build static fallbacks.
        AddProfileKeyOffsetCandidates(candidates, build, profile);
        return candidates;
    }

    inline std::vector<ResolverValueCandidate> PrioritizeKeyStateOffsetsForSlots(
        const std::vector<ResolverValueCandidate>& candidates,
        const ResolverValueCandidate& slotsCandidate,
        const SessionSlotsProfile& profile)
    {
        std::vector<ResolverValueCandidate> ordered;
        const auto isDynamicMethod = [](const char* method) {
            return method && (std::strncmp(method, "export_", 7) == 0 ||
                              std::strcmp(method, "pdb") == 0 ||
                              std::strncmp(method, "signature_", 10) == 0);
        };
        // Keep dynamically discovered offsets ahead of static per-slot heuristics.
        for (const ResolverValueCandidate& candidate : candidates) {
            if (isDynamicMethod(candidate.method))
                AddResolverCandidate(ordered, candidate.value, candidate.method);
        }
        if (EqualsNoCase(profile.moduleName, "win32k.sys") &&
            slotsCandidate.value == 0x86678) {
            AddResolverCandidate(ordered, 0x3800, "layout_86678");
        }

        for (const ResolverValueCandidate& candidate : candidates)
            AddResolverCandidate(ordered, candidate.value, candidate.method);
        return ordered;
    }

    inline uint64_t ResolveWin10ExportAddress(
        const KeyboardProxyProcess& proxy,
        DWORD build,
        std::string* failureDetails = nullptr)
    {
        kernelModuleName = "win32kbase.sys";
        KernelModuleInfo moduleInfo{};
        if (!ResolveKernelModuleInfoForPid(proxy.pid, kernelModuleName, moduleInfo) &&
            !ResolveKernelModuleInfo(kernelModuleName, moduleInfo)) {
            AppendResolverFailure(failureDetails, proxy, proxy.sessionId, "win10_module", 0);
            return 0;
        }

        std::vector<ResolverValueCandidate> addressCandidates;
        uint64_t address = ResolveExportAddress(proxy.pid, kernelModuleName.c_str(), "gafAsyncKeyState");
        AddResolverCandidate(addressCandidates, address, "export");

        uint64_t scannedRva = 0;
        if (TryScanWin10GafAsyncKeyStateRva(proxy.pid, moduleInfo, scannedRva))
            AddResolverCandidate(addressCandidates, moduleInfo.base + scannedRva, "signature");

        uint64_t pdbRva = 0;
        if (TryPdbSymbolRva(proxy.pid, moduleInfo, { "gafAsyncKeyState" }, pdbRva))
            AddResolverCandidate(addressCandidates, moduleInfo.base + pdbRva, "pdb");

        if (addressCandidates.empty()) {
            AppendResolverFailure(failureDetails, proxy, proxy.sessionId, "win10_gaf_export_sig_pdb", moduleInfo.base);
            return 0;
        }

        for (const ResolverValueCandidate& candidate : addressCandidates) {
            KeyStateBitmap probe{};
            const bool probeReadable = ReadRaw(proxy.pid, candidate.value, probe.data(), probe.size());
            if (!probeReadable) {
                AppendResolverFailure(
                    failureDetails,
                    proxy,
                    proxy.sessionId,
                    "win10_keystate_probe",
                    candidate.value,
                    0,
                    moduleInfo.base != 0 && candidate.value >= moduleInfo.base ? candidate.value - moduleInfo.base : 0,
                    candidate.method);
            }

            keyStateByteCount.store(kKeyStateByteCount, std::memory_order_release);
            keyStateReadPid.store(static_cast<int>(proxy.pid), std::memory_order_release);
            resolvedSessionId.store(proxy.sessionId, std::memory_order_release);
            uint64_t moduleBase = moduleInfo.base;
            resolvedModuleBase.store(moduleBase, std::memory_order_release);
            resolvedSlotsRva.store(moduleBase != 0 && candidate.value >= moduleBase ? candidate.value - moduleBase : 0, std::memory_order_release);
            resolvedSlotsPointer.store(0, std::memory_order_release);
            resolvedKeyStateOffset.store(0, std::memory_order_release);
            resolvedProxyPid.store(proxy.pid, std::memory_order_release);
            resolvedProxySessionId.store(proxy.sessionId, std::memory_order_release);
            resolvedViaAutoTable.store(true, std::memory_order_release);
            SetResolverDiagnosticText(
                "legacy_win32kbase",
                kernelModuleName.c_str(),
                candidate.method,
                candidate.method,
                "none");
            SetResolverFailureDetails(probeReadable ? std::string() :
                (failureDetails ? *failureDetails : "candidate bitmap probe unavailable"));

            Diagnostics::Info("DMA KeyState legacy resolver: build=%lu profile=legacy_win32kbase method=%s proxy=%s pid=%lu readPid=0x%lX session=%lu module=%s base=0x%llX slotsRva=0x%llX keyOffset=0x0 addr=0x%llX size=%zu.",
                static_cast<unsigned long>(build),
                candidate.method,
                proxy.name.c_str(),
                static_cast<unsigned long>(proxy.pid),
                static_cast<unsigned long>(KernelMemoryPid(proxy.pid)),
                static_cast<unsigned long>(proxy.sessionId),
                kernelModuleName.c_str(),
                static_cast<unsigned long long>(moduleBase),
                static_cast<unsigned long long>(moduleBase != 0 && candidate.value >= moduleBase ? candidate.value - moduleBase : 0),
                static_cast<unsigned long long>(candidate.value),
                keyStateByteCount.load(std::memory_order_acquire));
            return candidate.value;
        }

        return 0;
    }

    inline uint64_t ResolveSessionSlotsAddress(
        const KeyboardProxyProcess& proxy,
        DWORD build,
        const SessionSlotsProfile& profile,
        std::string* failureDetails = nullptr)
    {
        kernelModuleName = profile.moduleName;
        KernelModuleInfo moduleInfo{};
        uint64_t moduleBase = 0;
        if (ResolveKernelModuleInfoForPid(proxy.pid, kernelModuleName, moduleInfo) ||
            ResolveKernelModuleInfo(kernelModuleName, moduleInfo))
            moduleBase = moduleInfo.base;
        if (!moduleBase)
            moduleBase = ResolveKernelModuleBase(kernelModuleName);
        if (!moduleBase)
            moduleBase = ResolveKernelModuleBaseForPid(proxy.pid, kernelModuleName);
        if (!moduleBase) {
            AppendResolverFailure(failureDetails, proxy, 0, "module_base", 0);
            return 0;
        }

        uint64_t userSessionSlotOffset = 0;
        const std::vector<ResolverValueCandidate> slotsCandidates =
            BuildSessionSlotsRvaCandidates(proxy.pid, build, moduleInfo, profile, &userSessionSlotOffset);
        const std::vector<ResolverValueCandidate> baseKeyOffsetCandidates =
            BuildKeyStateOffsetCandidates(proxy.pid, build, profile);
        if (slotsCandidates.empty()) {
            AppendResolverFailure(failureDetails, proxy, 0, "slots_candidates", moduleBase);
            return 0;
        }
        if (baseKeyOffsetCandidates.empty()) {
            AppendResolverFailure(failureDetails, proxy, 0, "key_offset_candidates", moduleBase);
            return 0;
        }

        const bool logCandidateSummary =
            resolverCandidateLogCount.fetch_add(1, std::memory_order_relaxed) < 8;
        if (logCandidateSummary) {
            std::string slotsText;
            for (const ResolverValueCandidate& candidate : slotsCandidates) {
                char item[96] = {};
                std::snprintf(
                    item,
                    sizeof(item),
                    "%s0x%llX(%s)",
                    slotsText.empty() ? "" : ",",
                    static_cast<unsigned long long>(candidate.value),
                    candidate.method);
                slotsText += item;
            }
            std::string offsetsText;
            for (const ResolverValueCandidate& candidate : baseKeyOffsetCandidates) {
                char item[96] = {};
                std::snprintf(
                    item,
                    sizeof(item),
                    "%s0x%llX(%s)",
                    offsetsText.empty() ? "" : ",",
                    static_cast<unsigned long long>(candidate.value),
                    candidate.method);
                offsetsText += item;
            }
            Diagnostics::Info(
                "DMA KeyState resolver candidates: proxy=%s pid=%lu proxySession=%lu module=%s base=0x%llX slotDeref=0x%llX slots=[%s] keyOffsets=[%s].",
                proxy.name.c_str(),
                static_cast<unsigned long>(proxy.pid),
                static_cast<unsigned long>(proxy.sessionId),
                kernelModuleName.c_str(),
                static_cast<unsigned long long>(moduleBase),
                static_cast<unsigned long long>(userSessionSlotOffset),
                slotsText.c_str(),
                offsetsText.c_str());
        }

        std::vector<uint64_t> stateDerefOffsets;
        stateDerefOffsets.push_back(userSessionSlotOffset);
        if (userSessionSlotOffset != 0)
            stateDerefOffsets.push_back(0);

        for (const ResolverValueCandidate& slotsCandidate : slotsCandidates) {
            if (resolverStopRequested.load(std::memory_order_acquire))
                return 0;
            size_t slotsPointerReads = 0;
            size_t nonzeroSlotReads = 0;
            size_t nonzeroStateReads = 0;
            const std::vector<ResolverValueCandidate> keyOffsetCandidates =
                PrioritizeKeyStateOffsetsForSlots(
                    baseKeyOffsetCandidates,
                    slotsCandidate,
                    profile);
            for (const bool useKernelMemory : { false, true }) {
                const char* readMode = useKernelMemory ? "kernel" : "process";
                uint64_t slots = 0;
                const uint64_t slotsAddress = moduleBase + slotsCandidate.value;
                if (!ReadU64WithMode(proxy.pid, useKernelMemory, slotsAddress, slots) ||
                    !IsCanonicalKernelPointer(slots)) {
                    AppendResolverFailure(
                        failureDetails,
                        proxy,
                        0,
                        "slots",
                        slotsAddress,
                        slots,
                        slotsCandidate.value,
                        slotsCandidate.method,
                        0,
                        nullptr,
                        kInvalidSessionSlotIndex,
                        readMode);
                    continue;
                }
                ++slotsPointerReads;

                for (const DWORD sessionId : BuildSessionProbeList(proxy)) {
                    if (resolverStopRequested.load(std::memory_order_acquire))
                        return 0;
                    const DWORD slotIndex = sessionId - 1;
                    uint64_t slot = 0;
                    const uint64_t slotAddress = slots + (static_cast<uint64_t>(slotIndex) * sizeof(uint64_t));
                    if (!ReadU64WithMode(proxy.pid, useKernelMemory, slotAddress, slot) ||
                        !IsCanonicalKernelPointer(slot)) {
                        AppendResolverFailure(
                            failureDetails,
                            proxy,
                            sessionId,
                            "slot",
                            slotAddress,
                            slot,
                            slotsCandidate.value,
                            slotsCandidate.method,
                            0,
                            nullptr,
                            slotIndex,
                            readMode);
                        continue;
                    }
                    ++nonzeroSlotReads;

                    for (const uint64_t stateDerefOffset : stateDerefOffsets) {
                        uint64_t sessionState = 0;
                        const uint64_t statePtrAddress = slot + stateDerefOffset;
                        if (!ReadU64WithMode(proxy.pid, useKernelMemory, statePtrAddress, sessionState) ||
                            !IsCanonicalKernelPointer(sessionState)) {
                            AppendResolverFailure(
                                failureDetails,
                                proxy,
                                sessionId,
                                "state",
                                statePtrAddress,
                                sessionState,
                                slotsCandidate.value,
                                slotsCandidate.method,
                                0,
                                nullptr,
                                slotIndex,
                                readMode);
                            continue;
                        }
                        ++nonzeroStateReads;

                        for (const ResolverValueCandidate& keyOffsetCandidate : keyOffsetCandidates) {
                            if (resolverStopRequested.load(std::memory_order_acquire))
                                return 0;
                            const uint64_t keyStateAddress = sessionState + keyOffsetCandidate.value;
                            if (!IsCanonicalKernelPointer(keyStateAddress))
                                continue;
                            KeyStateBitmap probe{};
                            const bool probeReadable = ReadRawWithMode(
                                    proxy.pid,
                                    useKernelMemory,
                                    keyStateAddress,
                                    probe.data(),
                                    probe.size());
                            if (!probeReadable) {
                                AppendResolverFailure(
                                    failureDetails,
                                    proxy,
                                    sessionId,
                                    "keystate_probe",
                                    keyStateAddress,
                                    0,
                                    slotsCandidate.value,
                                    slotsCandidate.method,
                                    keyOffsetCandidate.value,
                                    keyOffsetCandidate.method,
                                    slotIndex,
                                    readMode);
                                continue;
                            }

                            keyStateByteCount.store(kKeyStateByteCount, std::memory_order_release);
                            keyStateReadPid.store(static_cast<int>(proxy.pid), std::memory_order_release);
                            keyStateReadUsesKernelMemory.store(useKernelMemory, std::memory_order_release);
                            resolvedSessionId.store(sessionId, std::memory_order_release);
                            resolvedSlotIndex.store(slotIndex, std::memory_order_release);
                            resolvedModuleBase.store(moduleBase, std::memory_order_release);
                            resolvedSlotsRva.store(slotsCandidate.value, std::memory_order_release);
                            resolvedSlotsPointer.store(slots, std::memory_order_release);
                            resolvedKeyStateOffset.store(keyOffsetCandidate.value, std::memory_order_release);
                            resolvedProxyPid.store(proxy.pid, std::memory_order_release);
                            resolvedProxySessionId.store(proxy.sessionId, std::memory_order_release);
                            resolvedViaAutoTable.store(true, std::memory_order_release);
                            SetResolverDiagnosticText(
                                profile.label,
                                kernelModuleName.c_str(),
                                "session_slots",
                                slotsCandidate.method,
                                keyOffsetCandidate.method);
                            SetResolverFailureDetails(std::string());

                            Diagnostics::Info("DMA KeyState auto resolver: build=%lu profile=%s method=session_slots proxy=%s pid=%lu readPid=0x%lX readMode=%s proxySession=%lu session=%lu slotIndex=%lu module=%s base=0x%llX slotsRva=0x%llX slotsMethod=%s slots=0x%llX slot=0x%llX slotDeref=0x%llX state=0x%llX keyOffset=0x%llX keyOffsetMethod=%s addr=0x%llX size=%zu.",
                                static_cast<unsigned long>(build),
                                profile.label,
                                proxy.name.c_str(),
                                static_cast<unsigned long>(proxy.pid),
                                static_cast<unsigned long>(EffectiveReadPid(proxy.pid, useKernelMemory)),
                                readMode,
                                static_cast<unsigned long>(proxy.sessionId),
                                static_cast<unsigned long>(sessionId),
                                static_cast<unsigned long>(slotIndex),
                                kernelModuleName.c_str(),
                                static_cast<unsigned long long>(moduleBase),
                                static_cast<unsigned long long>(slotsCandidate.value),
                                slotsCandidate.method,
                                static_cast<unsigned long long>(slots),
                                static_cast<unsigned long long>(slot),
                                static_cast<unsigned long long>(stateDerefOffset),
                                static_cast<unsigned long long>(sessionState),
                                static_cast<unsigned long long>(keyOffsetCandidate.value),
                                keyOffsetCandidate.method,
                                static_cast<unsigned long long>(keyStateAddress),
                                keyStateByteCount.load(std::memory_order_acquire));
                            return keyStateAddress;
                        }
                    }
                }
            }
            if (logCandidateSummary) {
                Diagnostics::Info(
                    "DMA KeyState candidate exhausted: proxy=%s pid=%lu proxySession=%lu slotsRva=0x%llX slotsMethod=%s slotsPointerReads=%zu nonzeroSlots=%zu nonzeroStates=%zu.",
                    proxy.name.c_str(),
                    static_cast<unsigned long>(proxy.pid),
                    static_cast<unsigned long>(proxy.sessionId),
                    static_cast<unsigned long long>(slotsCandidate.value),
                    slotsCandidate.method,
                    slotsPointerReads,
                    nonzeroSlotReads,
                    nonzeroStateReads);
            }
        }

        return 0;
    }

    inline uint64_t ResolveGafAsyncKeyStateAddress()
    {
        if (mem.IsSimDma())
            return 0;
        auto session = mem.AcquireSession();
        if (!session || !mem.vHandle)
            return 0;
        std::vector<KeyboardProxyProcess> proxies;
        if (!FindKeyboardProxyProcesses(proxies)) {
            SetResolverDiagnosticText("none", "", "no_proxy", "none", "none");
            SetResolverFailureDetails("no interactive proxy process");
            resolvedProxyPid.store(0, std::memory_order_release);
            resolvedProxySessionId.store(0, std::memory_order_release);
            Diagnostics::Warn("DMA KeyState resolver could not find an interactive proxy process.");
            return 0;
        }

        const DWORD build = QueryWindowsBuild();
        std::string failureDetails;

        static constexpr SessionSlotsProfile kWin32kProfile{ 26200, "Win11 25H2+", "win32k.sys", 0x86678, 0x3800 };
        static constexpr SessionSlotsProfile kWin32k24H2Profile{ 26100, "Win11 24H2", "win32k.sys", 0x824F0, 0x3808 };
        static constexpr SessionSlotsProfile kWin32kSgdProfile{ 22621, "Win11 22H2/23H2", "win32ksgd.sys", 0x3110, 0x36A8 };

        const auto trySessionSlotsProfile = [&](const SessionSlotsProfile& profile) -> uint64_t {
            SetResolverDiagnosticText(
                profile.label,
                profile.moduleName,
                "session_slots",
                "pending",
                "pending");
            for (const KeyboardProxyProcess& proxy : proxies) {
                if (resolverStopRequested.load(std::memory_order_acquire))
                    return 0;
                if (const uint64_t address = ResolveSessionSlotsAddress(proxy, build, profile, &failureDetails))
                    return address;
            }
            return 0;
        };

        const auto tryLegacyWin32kbase = [&]() -> uint64_t {
            SetResolverDiagnosticText(
                "legacy_win32kbase",
                "win32kbase.sys",
                "legacy_export_signature",
                "pending",
                "none");
            for (const KeyboardProxyProcess& proxy : proxies) {
                if (resolverStopRequested.load(std::memory_order_acquire))
                    return 0;
                if (const uint64_t exportAddress = ResolveWin10ExportAddress(proxy, build, &failureDetails))
                    return exportAddress;
            }
            return 0;
        };

        const SessionSlotsProfile* primaryProfile = SelectSessionSlotsProfile(build);
        if (primaryProfile) {
            if (const uint64_t address = trySessionSlotsProfile(*primaryProfile))
                return address;
            // Cross-module fallback for Insider / transitional / custom Windows builds.
            if (EqualsNoCase(primaryProfile->moduleName, "win32k.sys")) {
                if (const uint64_t address = trySessionSlotsProfile(kWin32kSgdProfile))
                    return address;
            } else {
                if (const uint64_t address = trySessionSlotsProfile(build >= 26200 ? kWin32kProfile : kWin32k24H2Profile))
                    return address;
            }
            if (const uint64_t address = tryLegacyWin32kbase())
                return address;

            SetResolverFailureDetails(failureDetails);
            Diagnostics::Warn("DMA KeyState resolver failed. build=%lu candidates=%zu profile=%s module=%s method=session_slots details=%s",
                static_cast<unsigned long>(build),
                proxies.size(),
                primaryProfile->label,
                primaryProfile->moduleName,
                failureDetails.empty() ? "none" : failureDetails.c_str());
            return 0;
        }

        if (const uint64_t exportAddress = tryLegacyWin32kbase())
            return exportAddress;
        if (build >= 22000) {
            if (const uint64_t address = trySessionSlotsProfile(kWin32kSgdProfile))
                return address;
            if (const uint64_t address = trySessionSlotsProfile(kWin32k24H2Profile))
                return address;
        }

        SetResolverFailureDetails(failureDetails);
        Diagnostics::Warn("DMA KeyState resolver failed. build=%lu candidates=%zu profile=legacy_win32kbase module=win32kbase.sys method=export_signature details=%s",
            static_cast<unsigned long>(build),
            proxies.size(),
            failureDetails.empty() ? "none" : failureDetails.c_str());
        return 0;
    }

    inline KeyStateBitmap PackVirtualKeysToBitmap(const uint8_t rawKeys[256])
    {
        KeyStateBitmap bitmap{};
        if (!rawKeys)
            return bitmap;
        for (size_t vk = 0; vk < 256; ++vk) {
            if (rawKeys[vk] != 0)
                bitmap[vk / 4] |= static_cast<uint8_t>(1u << ((vk % 4) * 2));
        }
        return bitmap;
    }

    inline void PublishKeyStateSample(const KeyStateBitmap& latest, bool readOk, DWORD actual,
                                     uint64_t readStartedAtMs, uint64_t readCompletedAtMs,
                                     uint64_t expectedAddress = 0)
    {
        const bool ok = readOk && actual == kKeyStateByteCount;
        // The bitmap may have been read at any point in the call. Its oldest
        // possible age includes the read itself, not just time since return.
        const bool usable = ok && IsSampleTimestampFresh(readStartedAtMs, readCompletedAtMs);
        std::lock_guard<std::mutex> lock(keyStateMutex);
        if (expectedAddress != 0 &&
            gafAsyncKeyStateAddr.load(std::memory_order_acquire) != expectedAddress)
            return;
        lastSampleBytes.store(actual, std::memory_order_release);
        keyStateBitmap = usable ? latest : KeyStateBitmap{};
        if (usable && HasAnyKeyDownInBitmap(latest)) {
            lastActiveInputMs.store(readCompletedAtMs, std::memory_order_release);
        }
        if (ok) {
            lastSuccessfulSampleMs.store(readStartedAtMs, std::memory_order_release);
            // A slow successful read invalidates input, not the resolved address.
            consecutiveReadFailures.store(0, std::memory_order_release);
        } else if (consecutiveReadFailures.fetch_add(1, std::memory_order_acq_rel) + 1 >=
                   kReadFailuresBeforeResolve) {
            initialized.store(false, std::memory_order_release);
            gafAsyncKeyStateAddr.store(0, std::memory_order_release);
            const uint64_t backoffMs = mem.IsSimDma() ? kSimResolverRetryBackoffMs : kResolverRetryBackoffMs;
            nextResolveAttemptMs.store(readCompletedAtMs + backoffMs,
                                       std::memory_order_release);
            consecutiveReadFailures.store(0, std::memory_order_release);
        }
        sampleAvailable.store(usable, std::memory_order_release);
    }

    inline bool InitializeSimKeyState()
    {
        auto session = mem.AcquireSession();
        const SimDmaClient* sim = mem.SimClient();
        if (!session || !sim || !sim->IsInitialized()) {
            initialized.store(false, std::memory_order_release);
            sampleAvailable.store(false, std::memory_order_release);
            return false;
        }

        uint8_t rawKeys[256]{};
        const auto start = std::chrono::steady_clock::now();
        const uint64_t readStartedAtMs = GetTickCount64();
        const bool ok = sim->ReadVirtualKeys(rawKeys);
        const uint64_t readCompletedAtMs = GetTickCount64();
        if (!ok) {
            initialized.store(false, std::memory_order_release);
            sampleAvailable.store(false, std::memory_order_release);
            SetResolverDiagnosticText("SimDMA", "simdma", "sim_keystate_waiting", "shm", "virtualKeyState");
            return false;
        }

        keyStateByteCount.store(kKeyStateByteCount, std::memory_order_release);
        keyStateReadUsesKernelMemory.store(false, std::memory_order_release);
        gafAsyncKeyStateAddr.store(kSimKeyStateSentinelAddr, std::memory_order_release);
        initialized.store(true, std::memory_order_release);
        SetResolverDiagnosticText("SimDMA", "simdma", "sim_keystate", "shm", "virtualKeyState");
        SetResolverFailureDetails("");

        const KeyStateBitmap latest = PackVirtualKeysToBitmap(rawKeys);
        Diagnostics::RecordDmaRead(true, std::chrono::steady_clock::now() - start);
        PublishKeyStateSample(latest, true, static_cast<DWORD>(latest.size()),
                              readStartedAtMs, readCompletedAtMs, kSimKeyStateSentinelAddr);
        return true;
    }

    inline void UpdateSimKeyStates()
    {
        auto session = mem.AcquireSession();
        const SimDmaClient* sim = mem.SimClient();
        if (!session || !sim || !sim->IsInitialized()) {
            sampleAvailable.store(false, std::memory_order_release);
            return;
        }
        const uint64_t address = gafAsyncKeyStateAddr.load(std::memory_order_acquire);
        if (address != kSimKeyStateSentinelAddr || !initialized.load(std::memory_order_acquire)) {
            sampleAvailable.store(false, std::memory_order_release);
            return;
        }

        uint8_t rawKeys[256]{};
        const auto start = std::chrono::steady_clock::now();
        const uint64_t readStartedAtMs = GetTickCount64();
        const bool ok = sim->ReadVirtualKeys(rawKeys);
        const uint64_t readCompletedAtMs = GetTickCount64();
        Diagnostics::RecordDmaRead(ok, std::chrono::steady_clock::now() - start);
        const KeyStateBitmap latest = ok ? PackVirtualKeysToBitmap(rawKeys) : KeyStateBitmap{};
        PublishKeyStateSample(latest, ok, ok ? static_cast<DWORD>(latest.size()) : 0u,
                              readStartedAtMs, readCompletedAtMs, kSimKeyStateSentinelAddr);
    }

    inline bool Initialize()
    {
        if (mem.IsSimDma())
            return InitializeSimKeyState();

        auto session = mem.AcquireSession();
        if (!session || !mem.vHandle) {
            initialized.store(false, std::memory_order_release);
            sampleAvailable.store(false, std::memory_order_release);
            return false;
        }

        if (gafAsyncKeyStateAddr.load(std::memory_order_acquire) == 0)
            gafAsyncKeyStateAddr.store(ResolveGafAsyncKeyStateAddress(), std::memory_order_release);

        // A candidate address permits sampling; semantic confidence is diagnostic.
        const bool ok = gafAsyncKeyStateAddr.load(std::memory_order_acquire) != 0;
        initialized.store(ok, std::memory_order_release);
        return ok;
    }

    inline void UpdateKeyStates()
    {
        if (mem.IsSimDma()) {
            UpdateSimKeyStates();
            return;
        }

        auto session = mem.AcquireSession();
        V2::Memory::DmaAdmissionController::ScopedContext scope(V2::Memory::DmaReadClass::Control);
        auto admission = mem.AcquireAdmission();
        if (!session || !admission) {
            sampleAvailable.store(false, std::memory_order_release);
            return;
        }
        const uint64_t address = gafAsyncKeyStateAddr.load(std::memory_order_acquire);
        if (!address || !initialized.load(std::memory_order_acquire)) {
            sampleAvailable.store(false, std::memory_order_release);
            return;
        }

        KeyStateBitmap latest{};
        DWORD actual = 0;
        const auto start = std::chrono::steady_clock::now();
        const uint64_t readStartedAtMs = GetTickCount64();
        const bool ok = mem.vHandle && VMMDLL_MemReadEx(
            mem.vHandle,
            EffectiveReadPid(static_cast<DWORD>(keyStateReadPid.load(std::memory_order_acquire)),
                keyStateReadUsesKernelMemory.load(std::memory_order_acquire)),
            address, latest.data(), static_cast<DWORD>(latest.size()), &actual,
            VMMDLL_FLAG_NOCACHE | VMMDLL_FLAG_NOPAGING) != FALSE && actual == latest.size();
        const uint64_t readCompletedAtMs = GetTickCount64();
        Diagnostics::RecordDmaRead(ok, std::chrono::steady_clock::now() - start);
        PublishKeyStateSample(latest, ok, actual, readStartedAtMs, readCompletedAtMs, address);
    }

    inline KeyStateVkSample MakeVkSampleLocation(int vkCode)
    {
        KeyStateVkSample sample{};
        sample.vk = vkCode;

        if (vkCode < 0 || vkCode >= 256)
            return sample;

        sample.valid = true;
        sample.byteIndex = static_cast<size_t>(vkCode) / 4;
        sample.downMask = static_cast<uint8_t>(1u << ((vkCode % 4) * 2));
        return sample;
    }

    inline KeyStateVkSample SampleVkInBitmap(const KeyStateBitmap& bitmap, int vkCode)
    {
        KeyStateVkSample sample = MakeVkSampleLocation(vkCode);
        if (!sample.valid || sample.byteIndex >= bitmap.size())
            return sample;

        sample.available = true;
        sample.rawByte = bitmap[sample.byteIndex];
        sample.down = (sample.rawByte & sample.downMask) != 0;
        return sample;
    }

    inline bool IsKeyDownInBitmap(const KeyStateBitmap& bitmap, int vkCode)
    {
        return SampleVkInBitmap(bitmap, vkCode).down;
    }

    inline KeyStateVkSample SampleVkAt(int vkCode, uint64_t nowMs)
    {
        KeyStateVkSample sample = MakeVkSampleLocation(vkCode);
        if (!sample.valid)
            return sample;

        if (!initialized.load(std::memory_order_acquire) ||
            gafAsyncKeyStateAddr.load(std::memory_order_acquire) == 0) {
            return sample;
        }

        std::lock_guard<std::mutex> lock(keyStateMutex);
        if (!HasFreshSample(nowMs))
            return sample;
        return SampleVkInBitmap(keyStateBitmap, vkCode);
    }

    inline KeyStateVkSample SampleVk(int vkCode)
    {
        return SampleVkAt(vkCode, GetTickCount64());
    }

    inline bool IsKeyDown(int vkCode)
    {
        std::lock_guard<std::mutex> lock(keyStateMutex);
        return HasFreshSample(GetTickCount64()) && IsKeyDownInBitmap(keyStateBitmap, vkCode);
    }

    inline bool IsKeyPressed(int vkCode)
    {
        static KeyStateBitmap previousState{};

        if (vkCode < 0 || vkCode >= 256)
            return false;

        std::lock_guard<std::mutex> lock(keyStateMutex);
        if (!HasFreshSample(GetTickCount64())) {
            previousState = {};
            return false;
        }
        const bool currentlyDown = IsKeyDownInBitmap(keyStateBitmap, vkCode);
        const bool previouslyDown = IsKeyDownInBitmap(previousState, vkCode);
        const size_t stateIndex = static_cast<size_t>(vkCode) / 4;
        previousState[stateIndex] = keyStateBitmap[stateIndex];
        return currentlyDown && !previouslyDown;
    }

    inline void KeyStateThread()
    {
        Diagnostics::ScopedDmaCallsite tag(Diagnostics::DmaCallsite::KeyState);
        while (running.load(std::memory_order_acquire)) {
            const auto cycleStart = std::chrono::steady_clock::now();
            if (!initialized.load(std::memory_order_acquire)) {
                const uint64_t now = GetTickCount64();
                if (now >= nextResolveAttemptMs.load(std::memory_order_acquire)) {
                    Initialize();
                    const uint64_t backoffMs = mem.IsSimDma() ? kSimResolverRetryBackoffMs : kResolverRetryBackoffMs;
                    nextResolveAttemptMs.store(now + backoffMs,
                                               std::memory_order_release);
                }
            }
            if (!running.load(std::memory_order_acquire))
                break;
            UpdateKeyStates();
            if (running.load(std::memory_order_acquire)) {
                if (const auto auxPoll = hostInputAuxPollFn.load(std::memory_order_acquire))
                    auxPoll();
            }

            const uint64_t nowMs = GetTickCount64();
            const bool attached = mem.IsProcessInitialized();
            const bool dmaReady = IsDmaKeyStateReady();
            bool sampleFresh = false;
            bool anyKeyDown = false;
            {
                std::lock_guard<std::mutex> keyLock(keyStateMutex);
                sampleFresh = HasFreshSample(nowMs);
                if (sampleFresh)
                    anyKeyDown = HasAnyKeyDownInBitmap(keyStateBitmap);
            }
            const bool cursorActive = remoteCursorActive.load(std::memory_order_acquire);
            const bool armedHint = externalArmedHint.load(std::memory_order_acquire);
            if (anyKeyDown || cursorActive || armedHint)
                lastActiveInputMs.store(nowMs, std::memory_order_release);

            const AdaptivePollDecision decision = SelectAdaptivePollInterval(
                attached,
                dmaReady,
                sampleFresh,
                anyKeyDown,
                cursorActive,
                armedHint,
                lastActiveInputMs.load(std::memory_order_acquire),
                nowMs);
            currentPollMode.store(decision.mode, std::memory_order_release);
            effectivePollIntervalMs.store(decision.intervalMs, std::memory_order_release);

            const auto minNext = std::chrono::steady_clock::now() + std::chrono::milliseconds(1);
            const auto targetNext = cycleStart + std::chrono::milliseconds((std::max)(1, decision.intervalMs));
            const auto wakeAt = targetNext > minNext ? targetNext : minNext;
            std::unique_lock<std::mutex> lock(pollingWaitMutex);
            pollingWaitCondition.wait_until(lock, wakeAt, [] {
                return !running.load(std::memory_order_acquire);
            });
        }
    }

    inline void Start()
    {
        std::lock_guard<std::mutex> lifecycleLock(pollingLifecycleMutex);
        bool expected = false;
        if (!running.compare_exchange_strong(expected, true, std::memory_order_acq_rel))
            return;

        resolverStopRequested.store(false, std::memory_order_release);
        nextResolveAttemptMs.store(0, std::memory_order_release);
        pollingThread = std::thread(KeyStateThread);
    }

    inline void Stop()
    {
        std::lock_guard<std::mutex> lifecycleLock(pollingLifecycleMutex);
        {
            std::lock_guard<std::mutex> waitLock(pollingWaitMutex);
            running.store(false, std::memory_order_release);
            resolverStopRequested.store(true, std::memory_order_release);
        }
        pollingWaitCondition.notify_all();
        if (pollingThread.joinable())
            pollingThread.join();
        sampleAvailable.store(false, std::memory_order_release);
    }

    inline void SetAddress(uint64_t address)
    {
        std::lock_guard<std::mutex> lock(keyStateMutex);
        sampleAvailable.store(false, std::memory_order_release);
        keyStateBitmap = {};
        lastSampleBytes.store(0, std::memory_order_release);
        lastSuccessfulSampleMs.store(0, std::memory_order_release);
        if (address == 0)
            lastActiveInputMs.store(0, std::memory_order_release);
        consecutiveReadFailures.store(0, std::memory_order_release);
        nextResolveAttemptMs.store(0, std::memory_order_release);
        gafAsyncKeyStateAddr.store(address, std::memory_order_release);
        initialized.store(address != 0, std::memory_order_release);
    }

    // Called after Stop() has joined the resolver and sampler. Host-session
    // addresses and proxy PIDs cannot survive a device/host rebuild.
    inline void ResetForDmaRecovery()
    {
        SetAddress(0);
        detectedBuild.store(0, std::memory_order_release);
        keyStateReadPid.store(kSystemPid, std::memory_order_release);
        keyStateReadUsesKernelMemory.store(true, std::memory_order_release);
        resolvedSessionId.store(0, std::memory_order_release);
        resolvedSlotIndex.store(kInvalidSessionSlotIndex, std::memory_order_release);
        resolvedModuleBase.store(0, std::memory_order_release);
        resolvedSlotsRva.store(0, std::memory_order_release);
        resolvedSlotsPointer.store(0, std::memory_order_release);
        resolvedKeyStateOffset.store(0, std::memory_order_release);
        resolvedProxyPid.store(0, std::memory_order_release);
        resolvedProxySessionId.store(0, std::memory_order_release);
        resolvedViaAutoTable.store(false, std::memory_order_release);
        resolverCandidateLogCount.store(0, std::memory_order_release);
        SetResolverDiagnosticText("none", "", "device_reset", "none", "none");
        SetResolverFailureDetails("");
    }

} // namespace KeyState
