#include "Memory/Memory.h"
#include "Memory/SignaturePattern.hpp"
#include "Utils/RuntimeTrace.hpp"
#include "Utils/Diagnostics.hpp"

#include <thread>
#include <mutex>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cwctype>
#include <chrono>
#include <limits>
#include <memory>
#include <sstream>
#include <fstream>
#include <filesystem>

/* ------------------------------------------------------------------ */
/*  Helpers                                                            */
/* ------------------------------------------------------------------ */

#define _is_invalid(v)     if ((v) == NULL) return false
#define _is_invalid_r(v,r) if ((v) == NULL) return (r)

namespace {

	std::mutex g_runtimeLibraryMutex;
	std::mutex g_fixCr3Mutex;
	thread_local const Memory* t_drainedLifecycleMemory = nullptr;

    VMM_HANDLE InitializeVmm(DWORD argc, LPSTR* args)
    {
#if defined(UNLEASHED_DMA_SESSION_SELFTEST)
        return VMMDLL_Initialize(argc, args);
#else
        PLC_CONFIG_ERRORINFO error = nullptr;
        const auto handle = VMMDLL_InitializeEx(argc, args, &error);
        if (error) {
            if (error->dwVersion == LC_CONFIG_ERRORINFO_VERSION &&
                error->cbStruct >= sizeof(LC_CONFIG_ERRORINFO) && error->cwszUserText &&
                error->cwszUserText <= (error->cbStruct - sizeof(LC_CONFIG_ERRORINFO)) / sizeof(WCHAR)) {
                const int count = int(std::min<DWORD>(error->cwszUserText, 2048));
                char message[8193]{};
                const int length = WideCharToMultiByte(CP_UTF8, 0, error->wszUserText, count,
                    message, 8192, nullptr, nullptr);
                if (length > 0) LOG("[ERROR] LeechCore initialization: %.*s\n", length, message);
            }
            LcMemFree(error);
        }
        return handle;
#endif
    }

	std::wstring Utf8ToWide(const std::string& text)
	{
		if (text.empty())
			return {};

		const int required = MultiByteToWideChar(
			CP_UTF8, 0,
			text.data(), static_cast<int>(text.size()),
			nullptr, 0);
		if (required <= 0)
			return std::wstring(text.begin(), text.end());

		std::wstring wide(static_cast<size_t>(required), L'\0');
		MultiByteToWideChar(
			CP_UTF8, 0,
			text.data(), static_cast<int>(text.size()),
			wide.data(), required);
		return wide;
	}

	std::string BuildMemMapCachePath()
	{
		auto tempPath = std::filesystem::temp_directory_path();
		return (tempPath / ("UNDMA_DMA_mmap_" +
			std::to_string(GetCurrentProcessId()) + ".txt")).string();
	}

	std::filesystem::path GetExecutableDirectory()
	{
		wchar_t path[MAX_PATH] = {};
		const DWORD length = GetModuleFileNameW(nullptr, path, MAX_PATH);
		if (length == 0 || length == MAX_PATH)
			return std::filesystem::current_path();
		return std::filesystem::path(path).parent_path();
	}

	std::filesystem::path ResolveConfigPath(const std::string& configPath)
	{
		if (configPath.empty()) {
			const auto resolved = DmaDeviceConfig::ResolveDefaultPath(GetExecutableDirectory());
			if (resolved.migratedFromLegacy) {
				LOG("[INFO] Migrated legacy DMA config from %s to %s.\n",
					resolved.legacySource.string().c_str(), resolved.path.string().c_str());
			} else if (resolved.usedLegacyFallback) {
				LOG("[INFO] Using legacy DMA config fallback: %s.\n",
					resolved.path.string().c_str());
			}
			return resolved.path;
		}

		std::filesystem::path path = DmaDeviceConfig::Utf8Path(configPath);
		if (path.is_relative())
			path = std::filesystem::current_path() / path;
		return path;
	}

	std::string Trim(std::string text)
	{
		auto notSpace = [](unsigned char c) { return !std::isspace(c); };
		text.erase(text.begin(), std::find_if(text.begin(), text.end(), notSpace));
		text.erase(std::find_if(text.rbegin(), text.rend(), notSpace).base(), text.end());
		return text;
	}

	std::string ToLower(std::string text)
	{
		std::transform(text.begin(), text.end(), text.begin(),
			[](unsigned char c) { return static_cast<char>(std::tolower(c)); });
		return text;
	}

	bool StartsWithNoCase(const std::string& value, const std::string& prefix)
	{
		const std::string lowerValue = ToLower(value);
		const std::string lowerPrefix = ToLower(prefix);
		return lowerValue.size() >= lowerPrefix.size() &&
			lowerValue.compare(0, lowerPrefix.size(), lowerPrefix) == 0;
	}

	bool StartsWithNoCase(const std::string& value, const char* prefix)
	{
		return StartsWithNoCase(value, std::string(prefix ? prefix : ""));
	}

	bool TryLoadLibrary(const char* libraryName, HMODULE& handle, bool required)
	{
		if (handle)
		{
			LOG("[INFO] Runtime library already loaded: %s (%p).\n", libraryName, handle);
			return true;
		}

		const auto path = GetExecutableDirectory() / libraryName;
        handle = LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
		if (handle)
		{
			LOG("[INFO] Loaded runtime library: %s (%p).\n", libraryName, handle);
			return true;
		}

		const DWORD error = GetLastError();
		if (required)
			LOG("[ERROR] Required runtime library failed to load: %s (Win32 error %lu).\n",
				libraryName, static_cast<unsigned long>(error));
		else
			LOG("[WARN] Optional runtime library not loaded: %s (Win32 error %lu).\n",
				libraryName, static_cast<unsigned long>(error));
		return false;
	}

	/* ---- DTB / FixCr3 helpers ---- */

	std::atomic<uint64_t> cbSize{ 0x80000 };

	VOID cbAddFile(_Inout_ HANDLE h, _In_ LPSTR uszName, _In_ ULONG64 cb,
		_In_opt_ PVMMDLL_VFS_FILELIST_EXINFO pExInfo)
	{
		if (strcmp(uszName, "dtb.txt") == 0)
			cbSize.store(cb, std::memory_order_relaxed);
	}

	struct Info
	{
		uint32_t index;
		uint32_t process_id;
		uint64_t dtb;
		uint64_t kernelAddr;
		std::string name;
	};

	/* ---- LPSTR helpers (VMMDLL API uses non-const LPSTR) ---- */
	inline LPSTR ToLpstr(const char* s) { return const_cast<LPSTR>(s); }

} // anonymous namespace

/* ------------------------------------------------------------------ */
/*  Construction / destruction                                         */
/* ------------------------------------------------------------------ */

Memory::~Memory()
{
	if (vHandle || DMA_INITIALIZED.load(std::memory_order_acquire) || m_simClient.IsInitialized())
		CloseDma();
}

/* ------------------------------------------------------------------ */
/*  DMA device configuration                                           */
/* ------------------------------------------------------------------ */

const char* Memory::GetDeviceTypeName(DmaDeviceType deviceType) const
{
    switch (deviceType) {
    case DmaDeviceType::FTD3XX: return "fpga";
    case DmaDeviceType::FTD3XXWU: return "ft601";
    case DmaDeviceType::DRIVER: return "driver";
    case DmaDeviceType::RAWTCP: return "rawtcp";
    case DmaDeviceType::RAWUDP: return "rawudp";
    case DmaDeviceType::FT2232H: return "ft2232h";
    case DmaDeviceType::HVSAVEDSTATE: return "hvsavedstate";
    case DmaDeviceType::FILE_DUMP: return "file";
    case DmaDeviceType::SIMDMA: return "simdma";
    default: return "unknown";
    }
}

std::string Memory::BuildDeviceString(DmaDeviceType deviceType) const
{
    if (deviceType == m_deviceConfig.type) return m_deviceConfig.device;
    std::istringstream input(std::string("device=") + GetDeviceTypeName(deviceType));
    DmaDeviceConfig config;
    std::string error;
    return DmaDeviceConfig::Parse(input, GetExecutableDirectory(), config, error) ? config.device : "";
}

bool Memory::LoadDmaDeviceConfig(const std::string& configPath)
{
    if (IsDmaInitialized()) {
        LOG("[ERROR] Close the active DMA session before changing its source.\n");
        return false;
    }
    const auto path = ResolveConfigPath(configPath);
    std::ifstream file(path);
    DmaDeviceConfig config;
    std::string error;
    if (!file || !DmaDeviceConfig::Parse(file, path.parent_path(), config, error)) {
        LOG("[ERROR] DMA config %s: %s; previous settings retained.\n",
            path.string().c_str(), file ? error.c_str() : "file unavailable");
        return false;
    }
    m_deviceConfig = std::move(config);
    m_deviceType = m_deviceConfig.type;
    m_deviceString = m_deviceConfig.device;
    LOG("[INFO] DMA source configured: type=%s device=%s static=%d (connection not yet verified).\n",
        GetDeviceTypeName(m_deviceType), m_deviceString.c_str(), IsStaticSource());
    return true;
}

/* ------------------------------------------------------------------ */
/*  Library loading                                                    */
/* ------------------------------------------------------------------ */

bool Memory::EnsureRuntimeLibrariesLoaded()
{
#if defined(UNLEASHED_DMA_SESSION_SELFTEST)
	// This test target supplies every SDK symbol and links no DMA library.
	return true;
#else
	std::lock_guard<std::mutex> lock(g_runtimeLibraryMutex);

	LOG("[INFO] Loading DMA runtime libraries for device=%s.\n",
		GetDeviceTypeName(m_deviceType));

    const bool vmmLoaded = TryLoadLibrary("vmm.dll", hVMM, true);
    const bool leechCoreLoaded = TryLoadLibrary("leechcore.dll", hLEECHCORE, true);
    bool transportLoaded = true;
    switch (m_deviceType) {
    case DmaDeviceType::FTD3XX: {
        const bool custom = TryLoadLibrary("leechcore_driver.dll", hLEECHCORE_DRIVER, false);
        const bool modern = TryLoadLibrary("FTD3XXWU.dll", hFTD3XXWU, false);
        const bool legacy = TryLoadLibrary("FTD3XX.dll", hFTD3XX, false);
        transportLoaded = custom || modern || legacy;
        break;
    }
    case DmaDeviceType::FTD3XXWU: {
        const bool modern = TryLoadLibrary("FTD3XXWU.dll", hFTD3XXWU, false);
        const bool legacy = TryLoadLibrary("FTD3XX.dll", hFTD3XX, false);
        transportLoaded = modern || legacy;
        break;
    }
    case DmaDeviceType::DRIVER:
        transportLoaded = TryLoadLibrary("leechcore_driver.dll", hLEECHCORE_DRIVER, true); break;
    case DmaDeviceType::FT2232H:
        transportLoaded = TryLoadLibrary("FTD2XX.dll", hFTD2XX, true); break;
    case DmaDeviceType::RAWTCP:
        transportLoaded = TryLoadLibrary("leechcore_device_rawtcp.dll", hLEECHCORE_DEVICE_RAWTCP, true); break;
    case DmaDeviceType::HVSAVEDSTATE:
        transportLoaded = TryLoadLibrary("leechcore_device_hvsavedstate.dll", hLEECHCORE_DEVICE_HVSAVEDSTATE, true); break;
    default: break; // File and FPGA RawUDP are built into LeechCore.
    }
    if (!transportLoaded) {
        LOG("[ERROR] Required source transport is unavailable: %s.\n", GetDeviceTypeName(m_deviceType));
        return false;
    }

	if (!vmmLoaded || !leechCoreLoaded)
	{
		LOG("[ERROR] Failed to load required DMA runtime libraries.\n");
		return false;
	}

	LOG("[INFO] Runtime libraries loaded; device connection and reads are not yet verified.\n");
	return true;
#endif
}

/* ------------------------------------------------------------------ */
/*  Memory map dump (physical)                                         */
/* ------------------------------------------------------------------ */

bool Memory::DumpMemoryMap(const std::string& outputPath, bool debug)
{
	const std::string deviceString = m_deviceString.empty()
		? BuildDeviceString(m_deviceType)
		: m_deviceString;
	if (deviceString.empty())
	{
		LOG("[ERROR] Cannot dump memory map because DMA device string is empty.\n");
		return false;
	}

	LPSTR args[] = { (LPSTR)"-device", ToLpstr(deviceString.c_str()), (LPSTR)"-waitinitialize", (LPSTR)"-norefresh", (LPSTR)"", (LPSTR)"" };
	int argc = 4;
	if (debug)
	{
		args[argc++] = (LPSTR)"-v";
		args[argc++] = (LPSTR)"-printf";
	}

	VMM_HANDLE handle = InitializeVmm(argc, args);
	if (!handle)
	{
		LOG("[ERROR] Failed to open VMM handle for memory-map dump.\n");
		return false;
	}

	PVMMDLL_MAP_PHYSMEM pPhysMemMap = NULL;
	if (!VMMDLL_Map_GetPhysMem(handle, &pPhysMemMap))
	{
		LOG("[ERROR] Failed to query physical memory map.\n");
		VMMDLL_Close(handle);
		return false;
	}

	if (pPhysMemMap->dwVersion != VMMDLL_MAP_PHYSMEM_VERSION)
	{
		LOG("[ERROR] Unsupported physical memory map version.\n");
		VMMDLL_MemFree(pPhysMemMap);
		VMMDLL_Close(handle);
		return false;
	}

	if (pPhysMemMap->cMap == 0)
	{
		LOG("[ERROR] Physical memory map is empty.\n");
		VMMDLL_MemFree(pPhysMemMap);
		VMMDLL_Close(handle);
		return false;
	}

	std::stringstream sb;
	for (DWORD i = 0; i < pPhysMemMap->cMap; i++)
	{
		sb << std::hex << pPhysMemMap->pMap[i].pa << " "
			<< (pPhysMemMap->pMap[i].pa + pPhysMemMap->pMap[i].cb - 1)
			<< std::endl;
	}

	std::ofstream nFile(outputPath);
	nFile << sb.str();
	nFile.flush();
	nFile.close();
	const bool written = nFile.good();

	VMMDLL_MemFree(pPhysMemMap);
	LOG(written ? "[INFO] Physical memory map file written successfully.\n"
		: "[ERROR] Physical memory map file could not be written.\n");
	VMMDLL_Close(handle);
	return written;
}

/* ------------------------------------------------------------------ */
/*  FPGA configuration                                                 */
/* ------------------------------------------------------------------ */

static unsigned char abort2[4] = { 0x10, 0x00, 0x10, 0x00 };

bool Memory::SetFPGA()
{
	ULONG64 qwID = 0, qwVersionMajor = 0, qwVersionMinor = 0;
	const bool hasId = VMMDLL_ConfigGet(this->vHandle, LC_OPT_FPGA_FPGA_ID, &qwID) != FALSE;
	const bool hasMajor = VMMDLL_ConfigGet(this->vHandle, LC_OPT_FPGA_VERSION_MAJOR, &qwVersionMajor) != FALSE;
	const bool hasMinor = VMMDLL_ConfigGet(this->vHandle, LC_OPT_FPGA_VERSION_MINOR, &qwVersionMinor) != FALSE;
	if (!hasId || !hasMajor || !hasMinor)
	{
		LOG("[WARN] FPGA metadata query failed (id_ok=%d major_ok=%d minor_ok=%d). Proceeding with limited diagnostics.\n",
			hasId ? 1 : 0, hasMajor ? 1 : 0, hasMinor ? 1 : 0);
		return false;
	}

	LOG("[INFO] VMMDLL_ConfigGet: ID=%lli VERSION=%lli.%lli\n",
		qwID, qwVersionMajor, qwVersionMinor);

	if ((qwVersionMajor >= 4) && ((qwVersionMajor >= 5) || (qwVersionMinor >= 7)))
	{
        // Borrow this VMM session's device, never LeechCore's first "existing" device.
        ULONG64 deviceHandle = 0;
        if (!VMMDLL_ConfigGet(vHandle, VMMDLL_OPT_CORE_LEECHCORE_HANDLE, &deviceHandle) || !deviceHandle)
		{
			LOG("[WARN] FPGA configuration handle unavailable; skipping PCIe register flag reset and continuing with the initialized transport.\n");
			return false;
		}

#if !defined(UNLEASHED_OBSERVATION_ONLY)
        if (!LcCommand(reinterpret_cast<HANDLE>(deviceHandle), LC_CMD_FPGA_CFGREGPCIE_MARKWR | 0x002,
            4, reinterpret_cast<PBYTE>(&abort2), NULL, NULL)) {
            LOG("[WARN] FPGA PCIe register flag reset unavailable; continuing with the initialized transport.\n");
        } else {
            LOG("[INFO] FPGA PCIe register flag reset completed.\n");
        }
#endif
	}

	return true;
}

/* ------------------------------------------------------------------ */
/*  DMA initialization                                                 */
/* ------------------------------------------------------------------ */

bool Memory::InitDma(bool memMap, bool debug)
{
	return InitDma(m_deviceType, memMap, debug);
}

bool Memory::InitDma(DmaDeviceType deviceType, bool memMap, bool debug)
{
	std::lock_guard<std::mutex> lifecycleLock(m_sessionLifecycleMutex);
	if (m_cancelPending.load(std::memory_order_acquire))
		return false;
	if (DMA_INITIALIZED)
        return deviceType == m_deviceType;

    const auto deviceString = BuildDeviceString(deviceType);
	if (deviceString.empty())
	{
		LOG("[ERROR] DMA device '%s' is missing required configuration.\n",
			GetDeviceTypeName(deviceType));
		return false;
	}
    if (deviceType != m_deviceType) m_deviceConfig = {};
    m_deviceString = deviceString;
    m_deviceType = deviceType;
    m_deviceConfig.type = deviceType;
    m_deviceConfig.device = m_deviceString;

    if (IsSimDma()) {
        LOG("[INFO] DMA subsystem initialization started with device=simdma (%s).\n",
            m_deviceString.c_str());
        if (!m_simClient.Init(m_deviceConfig)) {
            LOG("[ERROR] SimDMA initialization failed.\n");
            return false;
        }
        DMA_INITIALIZED.store(true, std::memory_order_release);
        m_sessionAccess.Open();
        m_admission.Open(true);
        LOG("[INFO] DMA subsystem initialized: source=simdma target=%s profile=%s static=0; target attachment remains separate.\n",
            m_deviceConfig.simTarget.c_str(), m_deviceConfig.simProfile.c_str());
        return true;
    }

    if (IsStaticSource()) {
        const auto file = m_deviceType == DmaDeviceType::HVSAVEDSTATE ? m_deviceString.substr(15) : m_deviceString;
        std::error_code error;
        if (!std::filesystem::is_regular_file(DmaDeviceConfig::Utf8Path(file), error)) {
            LOG("[ERROR] Static memory source is not a readable file: %s\n", file.c_str());
            return false;
        }
        LOG("[INFO] Static source: target writes and physical runtime output disabled.\n");
    }

	if (!EnsureRuntimeLibrariesLoaded())
		return false;

	LOG("[INFO] DMA subsystem initialization started with device=%s (%s).\n",
		GetDeviceTypeName(m_deviceType), m_deviceString.c_str());

	bool useMemMap = !IsStaticSource() && (m_deviceConfig.memoryMap < 0 ? memMap : m_deviceConfig.memoryMap != 0);
	while (!m_cancelPending.load(std::memory_order_acquire))
	{
		// Argument storage must survive until VMMDLL_Initialize has returned.
		std::string mapPath;
		LPSTR args[] = {
			(LPSTR)"", (LPSTR)"-device", ToLpstr(m_deviceString.c_str()), (LPSTR)"-norefresh",
			(LPSTR)"", (LPSTR)"", (LPSTR)"", (LPSTR)""
		};
		DWORD argc = 4;
		if (debug)
		{
			args[argc++] = (LPSTR)"-v";
			args[argc++] = (LPSTR)"-printf";
		}

		if (useMemMap)
		{
			mapPath = BuildMemMapCachePath();
			// The target host has a different boot lifecycle from this computer.
			// An explicit map request always obtains a new host map.
			LOG("[INFO] Physical memory map acquisition started.\n");
			if (this->DumpMemoryMap(mapPath, debug))
			{
				args[argc++] = (LPSTR)"-memmap";
				args[argc++] = ToLpstr(mapPath.c_str());
			}
			else
				LOG("[WARN] Memory map acquisition failed. Continuing without memory map.\n");
		}

		if (m_cancelPending.load(std::memory_order_acquire))
			return false;
		{
            RuntimeTrace::SdkSpan activity(RuntimeTrace::SdkPhase::Initialize);
			this->vHandle = InitializeVmm(argc, args);
            activity.Result(this->vHandle!=nullptr);
        }
		if (this->vHandle)
			break;

		if (useMemMap)
		{
			useMemMap = false;
			LOG("[WARN] DMA initialization with memory map failed; retrying without.\n");
			continue;
		}

		LOG("[ERROR] DMA initialization failed. Verify %s device availability.\n",
			GetDeviceTypeName(m_deviceType));
		return false;
	}

	if (m_cancelPending.load(std::memory_order_acquire)) {
		if (vHandle) VMMDLL_Close(vHandle);
		vHandle = nullptr;
		return false;
	}

	if (m_deviceConfig.IsFpga())
	{
		ULONG64 FPGA_ID = 0, DEVICE_ID = 0;
		const bool hasFpgaId = VMMDLL_ConfigGet(this->vHandle, LC_OPT_FPGA_FPGA_ID, &FPGA_ID) != FALSE;
		const bool hasDeviceId = VMMDLL_ConfigGet(this->vHandle, LC_OPT_FPGA_DEVICE_ID, &DEVICE_ID) != FALSE;
		LOG("[INFO] FPGA identifier: %llu (ok=%d)\n", FPGA_ID, hasFpgaId ? 1 : 0);
		LOG("[INFO] Device identifier: %llu (ok=%d)\n", DEVICE_ID, hasDeviceId ? 1 : 0);

		if (!this->SetFPGA())
		{
			LOG("[WARN] Optional FPGA configuration step unavailable; continuing with the initialized transport.\n");
		}
	}
	else
	{
		LOG("[INFO] Skipping FPGA-specific configuration for device=%s.\n",
			GetDeviceTypeName(m_deviceType));
	}

	// The active session owns cache maintenance. Never disable automatic
	// process refresh unless we can independently validate process lifetime.
	if (!InitializeProcessMonitor()) {
		LOG("[ERROR] Uncached process monitor unavailable; check matching info.db/symbol support.\n");
		VMMDLL_Close(vHandle);
		vHandle = nullptr;
		return false;
	}
	DMA_INITIALIZED = true;
	m_sessionAccess.Open();
	m_admission.Open(true);
	LOG("[INFO] DMA subsystem initialized: source=%s static=%d; target attachment remains separate.\n",
        GetDeviceTypeName(m_deviceType), IsStaticSource());
	return true;
}

/* ------------------------------------------------------------------ */
/*  Attach to process                                                  */
/* ------------------------------------------------------------------ */

bool Memory::AttachToProcess(const std::string& process_name, bool applyCr3Fix)
{
	auto session = AcquireSession();
	if (!session)
		return false;
	std::lock_guard<std::recursive_mutex> processLock(m_processInfoMutex);
	if (m_cancelPending.load(std::memory_order_acquire))
		return false;
	if (!DMA_INITIALIZED)
	{
		LOG("[ERROR] AttachToProcess called before DMA initialization.\n");
		return false;
	}

	auto to_lower = [](std::string s) {
		std::transform(s.begin(), s.end(), s.begin(),
			[](unsigned char c) { return static_cast<char>(std::tolower(c)); });
		return s;
	};

	auto strip_exe = [&](std::string s) {
		std::string lower = to_lower(s);
		if (lower.size() > 4 && lower.substr(lower.size() - 4) == ".exe")
			return s.substr(0, s.size() - 4);
		return s;
	};

	auto canAccessProbeModules = [&](DWORD pid, const std::string& targetProcessName) -> bool {
		auto hasModule = [&](const std::string& moduleName) -> bool {
			return !moduleName.empty() &&
				VMMDLL_ProcessGetModuleBaseU(this->vHandle, pid, ToLpstr(moduleName.c_str())) != 0;
		};

		const std::string targetLower = to_lower(targetProcessName);
		const std::string targetBase = strip_exe(targetProcessName);
		const std::string targetBaseLower = to_lower(targetBase);
		const bool isCs2Target =
			targetLower == "cs2.exe" ||
			targetLower == "cs2" ||
			targetBaseLower == "cs2";

		if (isCs2Target)
			return hasModule("client.dll") || hasModule("engine2.dll");

		return hasModule(targetProcessName) ||
			(targetBase != targetProcessName && hasModule(targetBase));
	};

	const std::string target_name = to_lower(process_name);
	if (IsSimDma())
	{
		if (PROCESS_INITIALIZED && to_lower(current_process.process_name) == target_name &&
			m_simClient.CheckAttachedAlive())
		{
			if (!applyCr3Fix || m_simClient.FixCr3())
				return true;

			LOG("[INFO] Re-attaching %s (simdma) because CR3 check failed.\n",
				process_name.c_str());
		}

		PROCESS_INITIALIZED = false;
		m_currentPid.store(0, std::memory_order_release);
		current_process = {};
		m_simClient.Detach();

		const DWORD simPid = m_simClient.GetPidFromName(process_name);
		if (!simPid)
			return false;

		uint64_t simBase = 0;
		uint32_t simSize = 0;
		uint64_t simGen = 0;
		if (!m_simClient.Attach(simPid, simBase, simSize, simGen))
			return false;

		current_process.PID = static_cast<int>(simPid);
		current_process.process_name = process_name;
		current_process.base_address = static_cast<size_t>(simBase);
		current_process.base_size = static_cast<size_t>(simSize);
		current_process.created = simGen;
		m_currentPid.store(current_process.PID, std::memory_order_release);

		if (applyCr3Fix)
		{
			if (!FixCr3())
				LOG("[WARN] CR3 remediation was not confirmed for %s.\n", process_name.c_str());
			else
				LOG("[INFO] CR3 remediation completed for %s.\n", process_name.c_str());
		}

		if (m_cancelPending.load(std::memory_order_acquire))
		{
			m_simClient.Detach();
			m_currentPid.store(0, std::memory_order_release);
			current_process = {};
			return false;
		}

		LOG("[INFO] Target process attached (simdma).\n");
		LOG("[INFO] Process: %s\n", process_name.c_str());
		LOG("[INFO] PID: %i\n", current_process.PID);
		LOG("[INFO] Base address: 0x%llx\n", static_cast<unsigned long long>(current_process.base_address));
		LOG("[INFO] Image size: 0x%llx\n", static_cast<unsigned long long>(current_process.base_size));

		PROCESS_INITIALIZED = true;
		return true;
	}

	if (PROCESS_INITIALIZED && to_lower(current_process.process_name) == target_name)
	{
		if (applyCr3Fix && this->vHandle)
			VMMDLL_ConfigSet(this->vHandle, VMMDLL_OPT_REFRESH_ALL, 1);
		if (!applyCr3Fix || canAccessProbeModules(current_process.PID, process_name))
			return true;

		LOG("[INFO] Re-attaching %s because probe modules are not yet accessible.\n",
			process_name.c_str());
		PROCESS_INITIALIZED = false;
		m_currentPid.store(0, std::memory_order_release);
		current_process = {};
	}

	PROCESS_INITIALIZED = false;
	m_currentPid.store(0, std::memory_order_release);
	current_process = {};

	current_process.PID = GetPidFromName(process_name);
	if (!current_process.PID)
		return false;
	m_currentPid.store(current_process.PID, std::memory_order_release);

	current_process.process_name = process_name;

	if (applyCr3Fix)
	{
		if (!FixCr3())
			LOG("[WARN] CR3 remediation was not confirmed for %s.\n", process_name.c_str());
		else
			LOG("[INFO] CR3 remediation completed for %s.\n", process_name.c_str());
	}

	if (m_cancelPending.load(std::memory_order_acquire))
		return false;

	if (this->vHandle)
		VMMDLL_ConfigSet(this->vHandle, VMMDLL_OPT_REFRESH_ALL, 1);

	current_process.base_address = GetBaseDaddy(process_name);
	if (!current_process.base_address)
	{
		LOG("[WARN] Unable to resolve module base address for %s during attach. "
			"Continuing with PID-only attach.\n", process_name.c_str());
	}

	current_process.base_size = GetBaseSize(process_name);
	if (!current_process.base_size)
	{
		LOG("[WARN] Unable to resolve module image size for %s during attach. "
			"Continuing with PID-only attach.\n", process_name.c_str());
	}

	VMMDLL_PROCESS_INFORMATION information{};
	information.magic = VMMDLL_PROCESS_INFORMATION_MAGIC;
	information.wVersion = VMMDLL_PROCESS_INFORMATION_VERSION;
	SIZE_T informationSize = sizeof(information);
	ProcessLifetime::Sample lifetime;
	if (!VMMDLL_ProcessGetInformation(vHandle, current_process.PID, &information, &informationSize) ||
		!ReadProcessLifetime(information.win.vaEPROCESS, lifetime) ||
		!lifetime.Alive(current_process.PID, lifetime.created)) {
		LOG("[WARN] Target process lifetime could not be established; attach deferred.\n");
		m_currentPid.store(0, std::memory_order_release);
		current_process = {};
		return false;
	}
	current_process.eprocess = information.win.vaEPROCESS;
	current_process.created = lifetime.created;
	LOG("[INFO] Target process attached.\n");
	LOG("[INFO] Process: %s\n", process_name.c_str());
	LOG("[INFO] PID: %i\n", current_process.PID);
	LOG("[INFO] Base address: 0x%llx\n", current_process.base_address);
	LOG("[INFO] Image size: 0x%llx\n", current_process.base_size);

	PROCESS_INITIALIZED = true;
	return true;
}

/* ------------------------------------------------------------------ */
/*  Init convenience wrapper                                           */
/* ------------------------------------------------------------------ */

bool Memory::Init(std::string process_name, bool memMap, bool debug)
{
	if (!InitDma(memMap, debug))
		return false;
	return AttachToProcess(process_name, true);
}

void Memory::DetachProcess()
{
	std::lock_guard<std::recursive_mutex> processLock(m_processInfoMutex);
	PROCESS_INITIALIZED = false;
	m_currentPid.store(0, std::memory_order_release);
	current_process = {};
	m_simClient.Detach();
}

/* ------------------------------------------------------------------ */
/*  Close DMA                                                          */
/* ------------------------------------------------------------------ */

bool Memory::IsCurrentThreadInDrainedLifecycle() const noexcept
{
	return t_drainedLifecycleMemory == this;
}

void Memory::CloseDmaDrainedLocked()
{
	DMA_INITIALIZED.store(false, std::memory_order_release);
	std::lock_guard<std::recursive_mutex> processLock(m_processInfoMutex);
	std::lock_guard<std::mutex> lock(g_fixCr3Mutex);
	DetachProcess();
	{
		std::lock_guard<std::mutex> scatterLock(m_scatterMutex);
		// Admission is closed and every lease drained before native destruction.
		m_scatterHandles.clear();
	}
	if (vHandle)
	{
		VMMDLL_Close(vHandle);
		vHandle = nullptr;
	}
	if (m_simClient.IsInitialized())
	{
		m_simClient.Close();
	}
	m_cr3PluginsInitialized = false;
	m_processLayout = {};
	m_systemEprocess = m_systemCreated = 0;
}

void Memory::CloseDma()
{
	if (IsCurrentThreadInDrainedLifecycle())
	{
		CloseDmaDrainedLocked();
		return;
	}
	std::lock_guard<std::mutex> lifecycleLock(m_sessionLifecycleMutex);
	DMA_INITIALIZED.store(false, std::memory_order_release);
	m_simClient.NotifyCancel();
	// Close BOTH session and admission gates BEFORE waiting on any active lease/ticket,
	// so no caller can observe admissionOpen==true while CloseDma is draining.
	m_sessionAccess.CloseAdmission();
	m_admission.CloseAdmission();
	m_admission.WaitDrained();
	{
        RuntimeTrace::SdkSpan activity(RuntimeTrace::SdkPhase::SessionDrain);
        m_sessionAccess.WaitDrained();activity.Result(true);
    }
	CloseDmaDrainedLocked();
}

bool Memory::ExecuteDrainedLifecycleImpl(const char* reason,
	const std::function<void()>& onClear,
	const std::function<bool()>& onAction,
	bool reopenAfter) const
{
	if (IsCurrentThreadInDrainedLifecycle() || m_admission.CurrentThreadNestDepth() > 0)
		return false;
	std::lock_guard<std::mutex> lifecycleLock(m_sessionLifecycleMutex);
	// Phase 1: Close both admission gates first, then drain all active tickets and leases.
	m_sessionAccess.CloseAdmission();
	m_admission.CloseAdmission();
	m_admission.WaitDrained();
	m_sessionAccess.WaitDrained();
	m_admission.BumpEpochLockedOrDrained();

	struct ReopenGuard {
		const Memory* self;
		bool reopen;
		~ReopenGuard() {
			if (reopen && self->DMA_INITIALIZED.load(std::memory_order_acquire) && (self->vHandle != nullptr || self->IsSimDma())) {
				self->m_sessionAccess.Open();
				self->m_admission.Open(false);
			}
		}
	} reopenGuard{ this, reopenAfter };

	struct DrainedScope {
		const Memory* prev;
		explicit DrainedScope(const Memory* self) noexcept : prev(t_drainedLifecycleMemory) {
			t_drainedLifecycleMemory = self;
		}
		~DrainedScope() noexcept {
			t_drainedLifecycleMemory = prev;
		}
	} drainedScope{ this };

	// Phase 2: Clear all scatter handles and caller-owned transient caches while drained.
	{
		std::lock_guard<std::mutex> scatterLock(m_scatterMutex);
		m_scatterHandles.clear();
	}
	if (onClear)
		onClear();

	// Phase 3: Run exclusive lifecycle action (Refresh/FixCr3/Close).
	bool ok = true;
	const auto start = std::chrono::steady_clock::now();
	if (onAction)
		ok = onAction();

	LOG("[INFO] Drained DMA lifecycle: reason=%s ok=%d epoch=%llu elapsed_ms=%.3f\n",
		reason ? reason : "unspecified",
		ok ? 1 : 0,
		static_cast<unsigned long long>(m_admission.Epoch()),
		std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
	return ok;
}

bool Memory::ExecuteDrainedLifecycle(const char* reason,
	const std::function<void()>& onClear,
	const std::function<bool()>& onAction,
	bool reopenAfter)
{
	return ExecuteDrainedLifecycleImpl(reason, onClear, onAction, reopenAfter);
}

bool Memory::ReadProcessLifetime(uint64_t address, ProcessLifetime::Sample& sample) const
{
	return ProcessLifetime::ReadSample(m_processLayout, address,
		[&](uint64_t location, void* destination, size_t size) {
			DWORD actual = 0;
			return VMMDLL_MemReadEx(vHandle, 4 | VMMDLL_PID_PROCESS_WITH_KERNELMEMORY,
				location, static_cast<PBYTE>(destination), static_cast<DWORD>(size), &actual,
				VMMDLL_FLAG_NOCACHE | VMMDLL_FLAG_NOPAGING | VMMDLL_FLAG_NOPAGING_IO) != FALSE && actual == size;
		}, sample);
}

bool Memory::InitializeProcessMonitor()
{
	m_processLayout = {};
	m_systemEprocess = m_systemCreated = 0;
	DWORD pidOffset = 0, createdOffset = 0, exitedOffset = 0;
	if (!VMMDLL_PdbTypeChildOffset(vHandle, (LPSTR)"nt", (LPSTR)"_EPROCESS", (LPSTR)"UniqueProcessId", &pidOffset) ||
		!VMMDLL_PdbTypeChildOffset(vHandle, (LPSTR)"nt", (LPSTR)"_EPROCESS", (LPSTR)"CreateTime", &createdOffset) ||
		!VMMDLL_PdbTypeChildOffset(vHandle, (LPSTR)"nt", (LPSTR)"_EPROCESS", (LPSTR)"ExitTime", &exitedOffset))
		return false;
	m_processLayout = { pidOffset, createdOffset, exitedOffset };
	VMMDLL_PROCESS_INFORMATION information{};
	information.magic = VMMDLL_PROCESS_INFORMATION_MAGIC;
	information.wVersion = VMMDLL_PROCESS_INFORMATION_VERSION;
	SIZE_T size = sizeof(information);
	ProcessLifetime::Sample sample;
	if (!VMMDLL_ProcessGetInformation(vHandle, 4, &information, &size) ||
		!ReadProcessLifetime(information.win.vaEPROCESS, sample) || !sample.Alive(4, sample.created))
		return false;
	m_systemEprocess = information.win.vaEPROCESS;
	m_systemCreated = sample.created;
	LOG("[INFO] Session refresh: explicit MEM/TLB maintenance; uncached lifetime monitor ready.\n");
	return true;
}

bool Memory::RefreshProcessMetadataDrainedLocked(const char* reason) const
{
	if (m_cancelPending.load(std::memory_order_acquire))
		return false;
	if (IsSimDma())
	{
		const auto start = std::chrono::steady_clock::now();
		const bool ok = m_simClient.RefreshMetadata();
		LOG("[INFO] Process metadata refresh (simdma): reason=%s ok=%d elapsed_ms=%.3f\n",
			reason ? reason : "unspecified", ok,
			std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
		return ok;
	}
	if (!vHandle)
		return false;
	const auto start = std::chrono::steady_clock::now();
	const bool ok = VMMDLL_ConfigSet(vHandle, VMMDLL_OPT_REFRESH_ALL, 1) != FALSE;
	LOG("[INFO] Process metadata refresh: reason=%s ok=%d elapsed_ms=%.3f\n",
		reason ? reason : "unspecified", ok,
		std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
	return ok;
}

bool Memory::RefreshProcessMetadata(const char* reason) const
{
	if (IsCurrentThreadInDrainedLifecycle())
		return RefreshProcessMetadataDrainedLocked(reason);
	if (!DMA_INITIALIZED.load(std::memory_order_acquire) || (!vHandle && !IsSimDma()) ||
		m_cancelPending.load(std::memory_order_acquire))
		return false;
	return ExecuteDrainedLifecycleImpl(
		reason ? reason : "refresh_process_metadata",
		{},
		[&]() {
			if (!DMA_INITIALIZED.load(std::memory_order_acquire))
				return false;
			return RefreshProcessMetadataDrainedLocked(reason);
		},
		true);
}

bool Memory::CheckSessionHealth() const
{
	if (m_cancelPending.load(std::memory_order_acquire))
		return false;
	std::lock_guard<std::mutex> healthLock(m_healthMaintenanceMutex);
	if (IsCurrentThreadInDrainedLifecycle()) {
		if (m_cancelPending.load(std::memory_order_acquire))
			return false;
		if (IsSimDma())
			return m_simClient.CheckSessionHealth();
		if (!vHandle || !m_systemEprocess)
			return false;
		if (!VMMDLL_ConfigSet(vHandle, VMMDLL_OPT_REFRESH_FREQ_MEM_PARTIAL, 1) ||
			!VMMDLL_ConfigSet(vHandle, VMMDLL_OPT_REFRESH_FREQ_TLB_PARTIAL, 1))
			return false;
		ProcessLifetime::Sample sample;
		const auto start = std::chrono::steady_clock::now();
		const bool ok = ReadProcessLifetime(m_systemEprocess, sample) && sample.Alive(4, m_systemCreated);
		Diagnostics::RecordDmaRead(ok, std::chrono::steady_clock::now() - start);
		return ok;
	}
	auto session = AcquireSession();
	V2::Memory::DmaAdmissionController::ScopedContext scope(V2::Memory::DmaReadClass::Control);
	auto admission = AcquireAdmission();
	if (!session || !admission || m_cancelPending.load(std::memory_order_acquire))
		return false;
	if (IsSimDma())
		return m_simClient.CheckSessionHealth();
	if (!vHandle || !m_systemEprocess)
		return false;
	if (!VMMDLL_ConfigSet(vHandle, VMMDLL_OPT_REFRESH_FREQ_MEM_PARTIAL, 1) ||
		!VMMDLL_ConfigSet(vHandle, VMMDLL_OPT_REFRESH_FREQ_TLB_PARTIAL, 1))
		return false;
	ProcessLifetime::Sample sample;
	const auto start = std::chrono::steady_clock::now();
	const bool ok = ReadProcessLifetime(m_systemEprocess, sample) && sample.Alive(4, m_systemCreated);
	Diagnostics::RecordDmaRead(ok, std::chrono::steady_clock::now() - start);
	return ok;
}

bool Memory::CheckAttachedProcessAlive() const
{
	auto session = AcquireSession();
	V2::Memory::DmaAdmissionController::ScopedContext scope(V2::Memory::DmaReadClass::Control);
	auto admission = AcquireAdmission();
	if (!session || !admission || m_cancelPending.load(std::memory_order_acquire))
		return false;
	if (IsSimDma())
	{
		std::lock_guard<std::recursive_mutex> processLock(m_processInfoMutex);
		return PROCESS_INITIALIZED.load() && m_simClient.CheckAttachedAlive();
	}
	if (!vHandle)
		return false;
	std::lock_guard<std::recursive_mutex> processLock(m_processInfoMutex);
	ProcessLifetime::Sample sample;
	return PROCESS_INITIALIZED && ReadProcessLifetime(current_process.eprocess, sample) &&
		sample.Alive(current_process.PID, current_process.created);
}

bool Memory::CheckAttachedImageReadable() const
{
	auto session = AcquireSession();
	V2::Memory::DmaAdmissionController::ScopedContext scope(V2::Memory::DmaReadClass::Control);
	auto admission = AcquireAdmission();
	if (!session || !admission || m_cancelPending.load(std::memory_order_acquire))
		return false;
	uint64_t base = 0;
	DWORD pid = 0;
	{
		std::lock_guard<std::recursive_mutex> processLock(m_processInfoMutex);
		if (!PROCESS_INITIALIZED || !current_process.PID || !current_process.base_address)
			return false;
		base = current_process.base_address;
		pid = current_process.PID;
	}
	IMAGE_DOS_HEADER dos{};
	if (IsSimDma())
	{
		const bool ok = m_simClient.Read(base, &dos, sizeof(dos), m_cancelPending, false);
		return ok && dos.e_magic == IMAGE_DOS_SIGNATURE;
	}
	if (!vHandle)
		return false;
	DWORD actual = 0;
	const bool ok = VMMDLL_MemReadEx(
		vHandle,
		pid,
		base,
		reinterpret_cast<PBYTE>(&dos),
		sizeof(dos),
		&actual,
		VMMDLL_FLAG_NOCACHE | VMMDLL_FLAG_NOPAGING | VMMDLL_FLAG_NOPAGING_IO) != FALSE;
	return ok && actual == sizeof(dos) && dos.e_magic == IMAGE_DOS_SIGNATURE;
}

/* ------------------------------------------------------------------ */
/*  PID lookup                                                         */
/* ------------------------------------------------------------------ */

DWORD Memory::GetPidFromName(const std::string& process_name)
{
	auto session = AcquireSession();
	if (!session || m_cancelPending.load(std::memory_order_acquire))
		return 0;
	if (IsSimDma())
		return m_simClient.GetPidFromName(process_name);
	if (!vHandle)
		return 0;
	DWORD pid = 0;
	VMMDLL_PidGetFromName(this->vHandle, (LPSTR)process_name.c_str(), &pid);
	if (pid)
		return pid;

	// Try without ".exe" suffix.
	std::string base_name = process_name;
	if (base_name.size() > 4)
	{
		std::string tail = base_name.substr(base_name.size() - 4);
		std::transform(tail.begin(), tail.end(), tail.begin(),
			[](unsigned char c) { return static_cast<char>(std::tolower(c)); });
		if (tail == ".exe")
			base_name = base_name.substr(0, base_name.size() - 4);
	}

	if (base_name != process_name)
	{
		VMMDLL_PidGetFromName(this->vHandle, (LPSTR)base_name.c_str(), &pid);
		if (pid)
			return pid;
	}

	// Enumerate all processes and score candidates.
	PVMMDLL_PROCESS_INFORMATION process_info = NULL;
	DWORD total_processes = 0;
	if (!VMMDLL_ProcessGetInformationAll(this->vHandle, &process_info, &total_processes))
		return 0;

	auto to_lower = [](std::string s) {
		std::transform(s.begin(), s.end(), s.begin(),
			[](unsigned char c) { return static_cast<char>(std::tolower(c)); });
		return s;
	};

	const std::string target_a = to_lower(process_name);
	const std::string target_b = to_lower(base_name);
	const std::string target_c = to_lower(base_name + ".exe");

	struct Candidate
	{
		DWORD pid = 0;
		int score = 0;
		bool hasProcessModule = false;
		bool hasClientModule = false;
	};

	Candidate best = {};

	for (DWORD i = 0; i < total_processes; i++)
	{
		std::string short_name = process_info[i].szName ? process_info[i].szName : "";
		std::string long_name = process_info[i].szNameLong ? process_info[i].szNameLong : "";
		short_name = to_lower(short_name);
		long_name = to_lower(long_name);

		int score = 0;
		if (short_name == target_a || short_name == target_b || short_name == target_c)
			score = 4;
		else if (long_name == target_a || long_name == target_b || long_name == target_c)
			score = 3;
		else if (short_name.find(target_a) != std::string::npos ||
			long_name.find(target_a) != std::string::npos ||
			short_name.find(target_b) != std::string::npos ||
			long_name.find(target_b) != std::string::npos ||
			short_name.find(target_c) != std::string::npos ||
			long_name.find(target_c) != std::string::npos)
			score = 1;

		if (score == 0 || process_info[i].dwPID == 0)
			continue;

		const DWORD candidatePid = process_info[i].dwPID;
		const bool hasProcessModule =
			VMMDLL_ProcessGetModuleBaseU(this->vHandle, candidatePid, ToLpstr(process_name.c_str())) != 0 ||
			(base_name != process_name &&
				VMMDLL_ProcessGetModuleBaseU(this->vHandle, candidatePid, ToLpstr(base_name.c_str())) != 0);
		const bool hasClientModule =
			VMMDLL_ProcessGetModuleBaseU(this->vHandle, candidatePid, (LPSTR)"client.dll") != 0;

		const bool better =
			best.pid == 0 ||
			score > best.score ||
			(score == best.score && hasClientModule && !best.hasClientModule) ||
			(score == best.score && hasClientModule == best.hasClientModule &&
				hasProcessModule && !best.hasProcessModule) ||
			(score == best.score && hasClientModule == best.hasClientModule &&
				hasProcessModule == best.hasProcessModule && candidatePid > best.pid);

		if (better)
		{
			best.pid = candidatePid;
			best.score = score;
			best.hasProcessModule = hasProcessModule;
			best.hasClientModule = hasClientModule;
		}
	}

	VMMDLL_MemFree(process_info);
	if (best.pid)
		return best.pid;

	// All PIDs belong to the DMA host. A local process with the same name
	// cannot repair a missing host process or a broken host connection.
	return 0;
}

/* ------------------------------------------------------------------ */
/*  PID list                                                           */
/* ------------------------------------------------------------------ */

std::vector<int> Memory::GetPidListFromName(const std::string& name)
{
	auto session = AcquireSession();
	if (!session || m_cancelPending.load(std::memory_order_acquire))
		return {};
	if (IsSimDma())
	{
		const std::string lowerName = ToLower(name);
		if (!lowerName.empty() && std::string("overwatch.exe").find(lowerName) != std::string::npos)
		{
			const DWORD pid = m_simClient.GetPidFromName("Overwatch.exe");
			if (pid != 0)
				return { static_cast<int>(pid) };
		}
		return {};
	}
	if (!vHandle)
		return {};
	PVMMDLL_PROCESS_INFORMATION process_info = NULL;
	DWORD total_processes = 0;
	std::vector<int> list = {};

	if (!VMMDLL_ProcessGetInformationAll(this->vHandle, &process_info, &total_processes))
	{
		LOG("[!] Failed to get process list\n");
		return list;
	}

	for (size_t i = 0; i < total_processes; i++)
	{
		auto process = process_info[i];
		if (process.szNameLong && strstr(process.szNameLong, name.c_str()))
			list.push_back(process.dwPID);
	}

	VMMDLL_MemFree(process_info);
	return list;
}

/* ------------------------------------------------------------------ */
/*  Thread inventory (read-only, bounded stack probes)                 */
/* ------------------------------------------------------------------ */

bool Memory::SnapshotThreads(std::vector<ThreadSnapshot>& out) const
{
	out.clear();
#if defined(UNLEASHED_DMA_SESSION_SELFTEST)
	return false;
#else
	if (IsSimDma())
		return false;
	auto session = AcquireSession();
	V2::Memory::DmaAdmissionController::ScopedContext scope(V2::Memory::DmaReadClass::Ray);
	auto admission = AcquireAdmission();
	if (!session || !admission || !vHandle || m_cancelPending.load(std::memory_order_acquire))
		return false;
	const DWORD pid = m_currentPid.load(std::memory_order_acquire);
	if (!pid)
		return false;
	PVMMDLL_MAP_THREAD map = nullptr;
	if (!VMMDLL_Map_GetThread(vHandle, pid, &map) || !map)
		return false;
	out.reserve(map->cMap);
	for (DWORD i = 0; i < map->cMap; ++i)
	{
		const auto& entry = map->pMap[i];
		ThreadSnapshot snapshot{};
		snapshot.tid = entry.dwTID;
		snapshot.teb = entry.vaTeb;
		snapshot.stackBase = entry.vaStackBaseUser;
		snapshot.stackLimit = entry.vaStackLimitUser;
		snapshot.rip = entry.vaRIP;
		snapshot.rsp = entry.vaRSP;
		snapshot.running = entry.bRunning != 0;
		out.push_back(snapshot);
	}
	VMMDLL_MemFree(map);
	return true;
#endif
}

bool Memory::CaptureRaySetupSeedWithProbes(uint64_t context, uint64_t imageBase, uint32_t imageSize,
	int timeoutMs, RaySetupSeed& out,
	const ThreadEnumeratorFn& enumerateThreads,
	const PageReadFn& readMemory,
	const CancelCheckFn& isCancelledOrInvalid,
	const float* startHint, float startRadius)
{
	out = RaySetupSeed{};
	if (!context || !imageBase || !imageSize || !enumerateThreads || !readMemory)
		return false;
	auto aborted = [&]() -> bool {
		return isCancelledOrInvalid && isCancelledOrInvalid();
	};
	if (aborted())
		return false;
	const uint64_t deadline = GetTickCount64() + static_cast<uint64_t>((std::max)(1, timeoutMs));
	std::vector<ThreadSnapshot> threads;
	std::vector<uint8_t> raw(0x1000, 0);
	RaySetupSeed fallback;
	auto sleepCancellable = [&](uint64_t totalMs) -> bool {
		const uint64_t sleepEnd = (std::min)(deadline, GetTickCount64() + totalMs);
		while (GetTickCount64() < sleepEnd)
		{
			if (aborted())
				return false;
			const uint64_t now = GetTickCount64();
			if (now >= sleepEnd)
				break;
			Sleep(static_cast<DWORD>((std::min<uint64_t>)(10, sleepEnd - now)));
		}
		return !aborted();
	};
	while (GetTickCount64() < deadline)
	{
		if (aborted())
			return false;
		if (!enumerateThreads(threads) || threads.empty())
		{
			if (aborted())
				return false;
			if (!sleepCancellable(50))
				return false;
			continue;
		}
		bool deadlineReached = false;
		for (const auto& thread : threads)
		{
			if (aborted())
				return false;
			if (GetTickCount64() >= deadline)
			{
				deadlineReached = true;
				break;
			}
			if (!thread.stackBase || thread.stackBase <= thread.stackLimit)
				continue;
			const uint64_t size = (std::min<uint64_t>)(thread.stackBase - thread.stackLimit, 0x10000);
			const uint64_t begin = (thread.stackBase - size) & ~0xFFFull;
			for (uint64_t page = begin; page < thread.stackBase; page += 0x1000)
			{
				if (aborted())
					return false;
				if (GetTickCount64() >= deadline)
				{
					deadlineReached = true;
					break;
				}
				if (!readMemory(static_cast<uintptr_t>(page), raw.data(), raw.size()))
				{
					if (aborted())
						return false;
					continue;
				}
				for (size_t off = 0; off + 0x240 <= raw.size(); off += 8)
				{
					const uint64_t address = page + off;
					uint64_t list0 = 0, list1 = 0, list2 = 0, mask = 0, setupContext = 0;
					uint32_t cap0 = 0;
					std::memcpy(&list0, raw.data() + off + 0x60, 8);
					std::memcpy(&cap0, raw.data() + off + 0x6C, 4);
					std::memcpy(&list1, raw.data() + off + 0x90, 8);
					std::memcpy(&list2, raw.data() + off + 0xC0, 8);
					if (list0 != address + 0x70 || cap0 != 0x80000004 ||
						list1 != address + 0xA0 || list2 != address + 0xD0)
						continue;
					std::memcpy(&mask, raw.data() + off + 0x58, 8);
					if (mask != 0x0690000000000017ull && mask != 0x0690000000000002ull)
						continue;
					std::memcpy(&setupContext, raw.data() + off + 0x1F0, 8);
					if (setupContext != context)
						continue;
					if (aborted())
						return false;
					uint64_t vtable = 0;
					if (!readMemory(static_cast<uintptr_t>(context), &vtable, sizeof(vtable)))
					{
						if (aborted())
							return false;
						continue;
					}
					if (vtable < imageBase || vtable >= imageBase + imageSize)
						continue;
					float start[3] = {};
					std::memcpy(start, raw.data() + off, sizeof(start));
					if (startHint && startRadius > 0.0f)
					{
						if (!std::isfinite(start[0]) || !std::isfinite(start[1]) || !std::isfinite(start[2]))
							continue;
						const double dx = static_cast<double>(start[0]) - startHint[0];
						const double dy = static_cast<double>(start[1]) - startHint[1];
						const double dz = static_cast<double>(start[2]) - startHint[2];
						if (dx * dx + dy * dy + dz * dz >
							static_cast<double>(startRadius) * startRadius)
							continue;
					}
					RaySetupSeed candidate;
					candidate.found = true;
					candidate.setup = address;
					std::memcpy(&candidate.auxCallback, raw.data() + off + 0x1A0, 8);
					std::memcpy(&candidate.filterObject, raw.data() + off + 0x1E8, 8);
					std::memcpy(&candidate.sceneObject2, raw.data() + off + 0x1F8, 8);
					std::memcpy(&candidate.localObject, raw.data() + off + 0x40, 8);
					std::memcpy(candidate.bytes, raw.data() + off, sizeof(candidate.bytes));
					std::memcpy(candidate.start, candidate.bytes, sizeof(candidate.start));
					std::memcpy(candidate.end, candidate.bytes + 0x10, sizeof(candidate.end));
					uint32_t filterCount = 0;
					std::memcpy(&filterCount, raw.data() + off + 0x68, 4);
					candidate.filterCount = (std::min)(filterCount, 4u);
					for (uint32_t i = 0; i < candidate.filterCount; ++i)
						std::memcpy(&candidate.filterItems[i], raw.data() + off + 0x70 + i * 8, 8);
					// Setups with at least one filter entry are the ones whose world query
					// answers real geometry; an empty list makes the query hit the local
					// player's own body first (or return clear for long rays).
					if (candidate.filterCount > 0)
					{
						if (aborted())
							return false;
						out = candidate;
						return true;
					}
					if (!fallback.found)
						fallback = candidate;
				}
			}
			if (deadlineReached)
				break;
		}
		if (aborted())
			return false;
		if (deadlineReached)
			break;
		if (!sleepCancellable(10))
			return false;
	}
	if (fallback.found && !aborted())
	{
		out = fallback;
		return true;
	}
	return false;
}

bool Memory::CaptureRaySetupSeed(uint64_t context, uint64_t imageBase, uint32_t imageSize,
	int timeoutMs, RaySetupSeed& out, const float* startHint, float startRadius) const
{
	out = RaySetupSeed{};
	if (IsSimDma())
		return false;
	if (!context || !imageBase || !imageSize)
		return false;
	const uint64_t startEpoch = AdmissionEpoch();
	const int startPid = m_currentPid.load(std::memory_order_acquire);
	if (startPid == 0)
		return false;
	V2::Memory::DmaAdmissionController::ScopedContext scope(V2::Memory::DmaReadClass::Ray);
	auto isCancelledOrInvalid = [&]() -> bool {
		return m_cancelPending.load(std::memory_order_acquire) ||
			!DMA_INITIALIZED.load(std::memory_order_acquire) ||
			!SessionActivity().admissionOpen ||
			AdmissionEpoch() != startEpoch ||
			m_currentPid.load(std::memory_order_acquire) != startPid;
	};
	return CaptureRaySetupSeedWithProbes(
		context, imageBase, imageSize, timeoutMs, out,
		[this](std::vector<ThreadSnapshot>& threads) { return SnapshotThreads(threads); },
		[this](uintptr_t address, void* buffer, size_t size) { return Read(address, buffer, size); },
		isCancelledOrInvalid,
		startHint, startRadius);
}

Memory::ProcessLookupResult Memory::FindProcessByNamePrefix(const std::string& namePrefix)
{
	auto session = AcquireSession();
	if (!session || m_cancelPending.load(std::memory_order_acquire))
		return {};
	ProcessLookupResult result = {};
	if (namePrefix.empty())
		return result;
	if (IsSimDma())
	{
		if (StartsWithNoCase("Overwatch.exe", namePrefix))
		{
			const DWORD pid = m_simClient.GetPidFromName("Overwatch.exe");
			if (pid != 0)
			{
				result.pid = pid;
				result.name = "Overwatch.exe";
			}
		}
		return result;
	}
	if (!vHandle)
		return {};

	PVMMDLL_PROCESS_INFORMATION process_info = NULL;
	DWORD total_processes = 0;
	if (this->vHandle &&
		VMMDLL_ProcessGetInformationAll(this->vHandle, &process_info, &total_processes))
	{
		for (DWORD i = 0; i < total_processes; i++)
		{
			const auto& process = process_info[i];
			if (process.dwPID == 0)
				continue;

			const std::string shortName = process.szName ? process.szName : "";
			const std::string longName = process.szNameLong ? process.szNameLong : "";
			if (StartsWithNoCase(shortName, namePrefix) || StartsWithNoCase(longName, namePrefix))
			{
				result.pid = process.dwPID;
				result.name = !longName.empty() ? longName : shortName;
				break;
			}
		}

		VMMDLL_MemFree(process_info);
		if (result)
			return result;
	}

	return result;
}

/* ------------------------------------------------------------------ */
/*  Module list                                                        */
/* ------------------------------------------------------------------ */

std::vector<std::string> Memory::GetModuleList(const std::string& process_name)
{
	auto session = AcquireSession();
	if (!session)
		return {};
	if (IsSimDma())
	{
		std::lock_guard<std::recursive_mutex> processLock(m_processInfoMutex);
		if (!PROCESS_INITIALIZED.load())
			return {};
		return { current_process.process_name.empty() ? "Overwatch.exe" : current_process.process_name };
	}
	if (!vHandle)
		return {};
	std::lock_guard<std::recursive_mutex> processLock(m_processInfoMutex);
	std::vector<std::string> list = {};
	PVMMDLL_MAP_MODULE module_info = NULL;
	if (!VMMDLL_Map_GetModuleU(this->vHandle, current_process.PID, &module_info,
		VMMDLL_MODULE_FLAG_NORMAL))
	{
		LOG("[!] Failed to get module list\n");
		return list;
	}

	for (size_t i = 0; i < module_info->cMap; i++)
	{
		auto module = module_info->pMap[i];
		list.push_back(module.uszText);
	}

	VMMDLL_MemFree(module_info);
	return list;
}

/* ------------------------------------------------------------------ */
/*  Process information                                                */
/* ------------------------------------------------------------------ */

VMMDLL_PROCESS_INFORMATION Memory::GetProcessInformation()
{
	auto session = AcquireSession();
	if (!session || !vHandle)
		return {};
	std::lock_guard<std::recursive_mutex> processLock(m_processInfoMutex);
	VMMDLL_PROCESS_INFORMATION info = {};
	SIZE_T process_information = sizeof(VMMDLL_PROCESS_INFORMATION);
	ZeroMemory(&info, sizeof(VMMDLL_PROCESS_INFORMATION));
	info.magic = VMMDLL_PROCESS_INFORMATION_MAGIC;
	info.wVersion = VMMDLL_PROCESS_INFORMATION_VERSION;

	if (!VMMDLL_ProcessGetInformation(this->vHandle, current_process.PID,
		&info, &process_information))
	{
		LOG("[!] Failed to find process information\n");
		return {};
	}

	LOG("[+] Found process information\n");
	return info;
}

/* ------------------------------------------------------------------ */
/*  Module base address / size                                         */
/* ------------------------------------------------------------------ */

size_t Memory::GetBaseDaddy(std::string module_name)
{
	auto session = AcquireSession();
	if (!session)
		return 0;
	if (IsSimDma())
	{
		std::lock_guard<std::recursive_mutex> processLock(m_processInfoMutex);
		const std::string lower = ToLower(module_name);
		const std::string procLower = ToLower(current_process.process_name);
		if (lower == "overwatch.exe" || lower == "overwatch" || (!procLower.empty() && lower == procLower))
		{
			const size_t base = current_process.base_address
				? current_process.base_address
				: static_cast<size_t>(m_simClient.AttachedImageBase());
			if (base)
			{
				LOG("[INFO] Base address resolved (simdma) for %s at 0x%p.\n",
					module_name.c_str(), reinterpret_cast<void*>(base));
			}
			return base;
		}
		return 0;
	}
	if (!vHandle)
		return 0;
	std::lock_guard<std::recursive_mutex> processLock(m_processInfoMutex);
	ULONG64 base = VMMDLL_ProcessGetModuleBaseU(this->vHandle,
		current_process.PID, module_name.data());
	if (base)
	{
		LOG("[INFO] Base address resolved for %s at 0x%p.\n",
			module_name.c_str(), (void*)base);
		return static_cast<size_t>(base);
	}

	// Fallback: map lookup by wide-string name.
	std::wstring str(module_name.begin(), module_name.end());
	PVMMDLL_MAP_MODULEENTRY module_info = nullptr;
	if (VMMDLL_Map_GetModuleFromNameW(this->vHandle, current_process.PID,
		const_cast<LPWSTR>(str.c_str()), &module_info, VMMDLL_MODULE_FLAG_NORMAL))
	{
		LOG("[INFO] Base address resolved for %s at 0x%p.\n",
			module_name.c_str(), reinterpret_cast<void*>(module_info->vaBase));
		const auto result = module_info->vaBase;
		VMMDLL_MemFree(module_info);
		return result;
	}

	return 0;
}

size_t Memory::GetBaseSize(std::string module_name)
{
	auto session = AcquireSession();
	if (!session)
		return 0;
	if (IsSimDma())
	{
		std::lock_guard<std::recursive_mutex> processLock(m_processInfoMutex);
		const std::string lower = ToLower(module_name);
		const std::string procLower = ToLower(current_process.process_name);
		if (lower == "overwatch.exe" || lower == "overwatch" || (!procLower.empty() && lower == procLower))
		{
			const size_t size = current_process.base_size
				? current_process.base_size
				: static_cast<size_t>(m_simClient.AttachedImageSize());
			if (size)
			{
				LOG("[INFO] Image size resolved (simdma) for %s at 0x%llx.\n",
					module_name.c_str(), static_cast<unsigned long long>(size));
			}
			return size;
		}
		return 0;
	}
	if (!vHandle)
		return 0;
	std::lock_guard<std::recursive_mutex> processLock(m_processInfoMutex);
	std::wstring str(module_name.begin(), module_name.end());
	PVMMDLL_MAP_MODULEENTRY module_info = nullptr;
	auto bResult = VMMDLL_Map_GetModuleFromNameW(this->vHandle,
		current_process.PID, const_cast<LPWSTR>(str.c_str()),
		&module_info, VMMDLL_MODULE_FLAG_NORMAL);
	if (bResult)
	{
		LOG("[INFO] Image size resolved for %s at 0x%llx.\n",
			module_name.c_str(),
			static_cast<unsigned long long>(module_info->cbImageSize));
		const auto result = module_info->cbImageSize;
		VMMDLL_MemFree(module_info);
		return result;
	}
	return 0;
}

/* ------------------------------------------------------------------ */
/*  CR3 fix                                                            */
/* ------------------------------------------------------------------ */

bool Memory::FixCr3()
{
	if (IsCurrentThreadInDrainedLifecycle())
		return FixCr3DrainedLocked();
	auto session = AcquireSession();
	if (!session)
		return false;
	return FixCr3DrainedLocked();
}

bool Memory::FixCr3DrainedLocked()
{
	if (m_cancelPending.load(std::memory_order_acquire))
		return false;
	if (IsSimDma())
	{
		std::lock_guard<std::recursive_mutex> processLock(m_processInfoMutex);
		return m_simClient.FixCr3();
	}
	if (!vHandle)
		return false;
	std::lock_guard<std::recursive_mutex> processLock(m_processInfoMutex);
	std::lock_guard<std::mutex> lock(g_fixCr3Mutex);

	auto to_lower = [](std::string s) {
		std::transform(s.begin(), s.end(), s.begin(),
			[](unsigned char c) { return static_cast<char>(std::tolower(c)); });
		return s;
	};

	auto strip_exe = [&](std::string s) {
		std::string lower = to_lower(s);
		if (lower.size() > 4 && lower.substr(lower.size() - 4) == ".exe")
			return s.substr(0, s.size() - 4);
		return s;
	};

	auto canAccessProbeModules = [&](DWORD pid) -> bool {
		auto hasModule = [&](const std::string& moduleName) -> bool {
			if (moduleName.empty()) return false;
			uint64_t base = VMMDLL_ProcessGetModuleBaseU(this->vHandle, pid, ToLpstr(moduleName.c_str()));
			if (base == 0) return false;

			IMAGE_DOS_HEADER dos = { 0 };
			DWORD read_size = 0;
			if (!VMMDLL_MemReadEx(this->vHandle, pid, base, (PBYTE)&dos,
				sizeof(IMAGE_DOS_HEADER), &read_size, VMMDLL_FLAG_NOCACHE))
				return false;
			return dos.e_magic == 0x5A4D;
		};

		const std::string targetLower = to_lower(current_process.process_name);
		const std::string targetBase = strip_exe(current_process.process_name);
		const std::string targetBaseLower = to_lower(targetBase);
		const bool isCs2Target =
			targetLower == "cs2.exe" ||
			targetLower == "cs2" ||
			targetBaseLower == "cs2";

		if (isCs2Target)
			return hasModule("client.dll") || hasModule("engine2.dll");

		return hasModule(current_process.process_name) ||
			(targetBase != current_process.process_name && hasModule(targetBase));
	};

	if (this->vHandle)
		VMMDLL_ConfigSet(this->vHandle, VMMDLL_OPT_REFRESH_ALL, 1);

	if (canAccessProbeModules(current_process.PID))
		return true;

	// Clear any stale manual DTB override before retrying the kernel DTB.
	VMMDLL_ConfigSet(this->vHandle, VMMDLL_OPT_PROCESS_DTB | current_process.PID, 0);
	VMMDLL_ConfigSet(this->vHandle, VMMDLL_OPT_REFRESH_ALL, 1);
	if (canAccessProbeModules(current_process.PID))
		return true;

	if (!m_cr3PluginsInitialized)
	{
		if (!VMMDLL_InitializePlugins(this->vHandle))
		{
			LOG("[ERROR] VMMDLL_InitializePlugins call failed.\n");
			return false;
		}
		m_cr3PluginsInitialized = true;
	}

	for (unsigned wait = 0; wait < 5; ++wait) {
		if (m_cancelPending.load(std::memory_order_acquire)) return false;
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
	}

	const auto progressDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
	bool progressReady = false;
	while (!m_cancelPending.load(std::memory_order_acquire) &&
		std::chrono::steady_clock::now() < progressDeadline)
	{
		BYTE bytes[4] = { 0 };
		DWORD i = 0;
		auto nt = VMMDLL_VfsReadW(this->vHandle,
			const_cast<LPWSTR>(L"\\misc\\procinfo\\progress_percent.txt"),
			bytes, 3, &i, 0);
		if (nt == VMMDLL_STATUS_SUCCESS && atoi(reinterpret_cast<LPSTR>(bytes)) == 100)
		{
			progressReady = true;
			break;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
	}

	if (!progressReady)
	{
		LOG("[WARN] CR3 plugin progress stopped or timed out.\n");
		return false;
	}

	VMMDLL_VFS_FILELIST2 VfsFileList;
	VfsFileList.dwVersion = VMMDLL_VFS_FILELIST_VERSION;
	VfsFileList.h = 0;
	VfsFileList.pfnAddDirectory = 0;
	VfsFileList.pfnAddFile = cbAddFile;
	cbSize.store(0x80000, std::memory_order_relaxed);

	if (!VMMDLL_VfsListU(this->vHandle,
		const_cast<LPSTR>("\\misc\\procinfo\\"), &VfsFileList))
		return false;

	const uint64_t dtbTextSize = cbSize.load(std::memory_order_relaxed);
	if (dtbTextSize == 0 || dtbTextSize > 16ULL * 1024ULL * 1024ULL)
	{
		LOG("[WARN] Invalid CR3 DTB list size: %llu.\n",
			static_cast<unsigned long long>(dtbTextSize));
		return false;
	}

	const size_t buffer_size = static_cast<size_t>(dtbTextSize) + 1u;
	std::vector<BYTE> bytes(buffer_size, 0);
	DWORD j = 0;
	auto nt = VMMDLL_VfsReadW(this->vHandle,
		const_cast<LPWSTR>(L"\\misc\\procinfo\\dtb.txt"),
		bytes.data(), static_cast<DWORD>(buffer_size - 1u), &j, 0);
	if (nt != VMMDLL_STATUS_SUCCESS)
		return false;

	std::vector<uint64_t> possible_dtbs = {};
	const size_t textSize = std::min(static_cast<size_t>(j), buffer_size - 1u);
	std::string lines(reinterpret_cast<char*>(bytes.data()), textSize);
	std::istringstream iss(lines);
	std::string line = "";

	while (std::getline(iss, line))
	{
		Info info = {};
		std::istringstream info_ss(line);
		if (info_ss >> std::hex >> info.index >> std::dec >> info.process_id
			>> std::hex >> info.dtb >> info.kernelAddr >> info.name)
		{
			if (info.process_id == 0)
				possible_dtbs.push_back(info.dtb);
			if (current_process.process_name.find(info.name) != std::string::npos)
				possible_dtbs.push_back(info.dtb);
		}
	}

	for (size_t i = 0; i < possible_dtbs.size(); i++)
	{
		if (m_cancelPending.load(std::memory_order_acquire)) return false;
		auto dtb = possible_dtbs[i];
		VMMDLL_ConfigSet(this->vHandle, VMMDLL_OPT_PROCESS_DTB | current_process.PID, dtb);
		VMMDLL_ConfigSet(this->vHandle, VMMDLL_OPT_REFRESH_ALL, 1);
		if (canAccessProbeModules(current_process.PID))
		{
			LOG("[INFO] DTB remediation completed.\n");
			return true;
		}
	}

	LOG("[WARN] DTB remediation did not find a valid candidate.\n");
	VMMDLL_ConfigSet(this->vHandle, VMMDLL_OPT_PROCESS_DTB | current_process.PID, 0);
	VMMDLL_ConfigSet(this->vHandle, VMMDLL_OPT_REFRESH_ALL, 1);
	return false;
}

/* ------------------------------------------------------------------ */
/*  Dump memory (PE)                                                   */
/* ------------------------------------------------------------------ */

bool Memory::DumpMemory(uintptr_t address, std::string path)
{
	LOG("[!] Memory dumping currently does not rebuild the IAT table, "
		"imports will be missing from the dump.\n");

	IMAGE_DOS_HEADER dos{};
	if (!Read(address, &dos, sizeof(IMAGE_DOS_HEADER)))
		return false;

	if (dos.e_magic != 0x5A4D)
	{
		LOG("[-] Invalid PE Header\n");
		return false;
	}

	if (dos.e_lfanew <= 0 || dos.e_lfanew > 0x100000)
	{
		LOG("[-] Invalid PE header offset\n");
		return false;
	}

	IMAGE_NT_HEADERS64 nt{};
	if (!Read(address + static_cast<uintptr_t>(dos.e_lfanew), &nt, sizeof(IMAGE_NT_HEADERS64)))
		return false;

	if (nt.Signature != IMAGE_NT_SIGNATURE || nt.OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC)
	{
		LOG("[-] Failed signature check\n");
		return false;
	}

	const size_t target_size = nt.OptionalHeader.SizeOfImage;
	if (target_size == 0 || target_size > static_cast<size_t>(std::numeric_limits<DWORD>::max()))
	{
		LOG("[-] Invalid PE image size\n");
		return false;
	}
	if (static_cast<size_t>(dos.e_lfanew) + sizeof(IMAGE_NT_HEADERS64) > target_size)
	{
		LOG("[-] PE headers exceed image bounds\n");
		return false;
	}

	const size_t sectionHeadersOffset =
		static_cast<size_t>(dos.e_lfanew) +
		FIELD_OFFSET(IMAGE_NT_HEADERS64, OptionalHeader) +
		nt.FileHeader.SizeOfOptionalHeader;
	const size_t sectionHeadersSize =
		static_cast<size_t>(nt.FileHeader.NumberOfSections) * sizeof(IMAGE_SECTION_HEADER);
	if (sectionHeadersOffset > target_size || sectionHeadersSize > target_size - sectionHeadersOffset)
	{
		LOG("[-] PE section headers exceed image bounds\n");
		return false;
	}

	auto target = std::unique_ptr<uint8_t[]>(new uint8_t[target_size]);

	if (!Read(address, target.get(), target_size))
		return false;

	auto nt_header = reinterpret_cast<PIMAGE_NT_HEADERS64>(target.get() + dos.e_lfanew);
	auto sections = reinterpret_cast<PIMAGE_SECTION_HEADER>(target.get() + sectionHeadersOffset);

	for (size_t i = 0; i < nt.FileHeader.NumberOfSections; i++, sections++)
	{
		LOG("[!] Rewriting file offsets at 0x%08X size 0x%08X\n",
			sections->VirtualAddress, sections->Misc.VirtualSize);
		sections->PointerToRawData = sections->VirtualAddress;
		sections->SizeOfRawData = sections->Misc.VirtualSize;
	}

	const auto& debugDirectory = nt_header->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DEBUG];
	if (debugDirectory.VirtualAddress != 0 &&
		target_size >= sizeof(IMAGE_DEBUG_DIRECTORY) &&
		static_cast<size_t>(debugDirectory.VirtualAddress) <= target_size - sizeof(IMAGE_DEBUG_DIRECTORY))
	{
		auto debug = reinterpret_cast<PIMAGE_DEBUG_DIRECTORY>(target.get() + debugDirectory.VirtualAddress);
		debug->PointerToRawData = debug->AddressOfRawData;
	}

	const auto widePath = Utf8ToWide(path);
	const auto dumped_file = CreateFileW(widePath.c_str(), GENERIC_WRITE, 0, NULL,
		CREATE_ALWAYS, FILE_ATTRIBUTE_COMPRESSED, NULL);
	if (dumped_file == INVALID_HANDLE_VALUE)
	{
		LOG("[!] Failed creating file: %i\n", GetLastError());
		return false;
	}

	if (!WriteFile(dumped_file, target.get(), static_cast<DWORD>(target_size), NULL, NULL))
	{
		LOG("[!] Failed writing file: %i\n", GetLastError());
		CloseHandle(dumped_file);
		return false;
	}

	LOG("[+] Successfully dumped memory at %s\n", path.c_str());
	CloseHandle(dumped_file);
	return true;
}

/* ------------------------------------------------------------------ */
/*  Signature scan                                                     */
/* ------------------------------------------------------------------ */

uint64_t Memory::FindSignature(const char* signature, uint64_t range_start,
	uint64_t range_end, int PID)
{
	if (!DMA_INITIALIZED.load(std::memory_order_acquire) ||
		m_cancelPending.load(std::memory_order_acquire))
		return 0;
	if (!signature || signature[0] == '\0' || range_start >= range_end)
		return 0;

	if (PID == 0)
		PID = m_currentPid.load(std::memory_order_acquire);

	if (IsSimDma())
	{
		auto session = AcquireSession();
		if (!session || m_cancelPending.load(std::memory_order_acquire))
			return 0;
		if (PID != 0 && PID != m_currentPid.load(std::memory_order_acquire))
			return 0;
		return m_simClient.FindSignature(signature, range_start, range_end, m_cancelPending);
	}
	if (!vHandle)
		return 0;

	const uint64_t startEpoch = m_admission.Epoch();
	constexpr size_t kMaxSignatureChunkBytes = 32 * 1024;

	return DmaSignature::Scan(signature, range_start, range_end,
        [&](uint64_t address, uint8_t* data, size_t size) -> size_t {
            size_t totalRead = 0;
            while (totalRead < size) {
                if (m_cancelPending.load(std::memory_order_acquire))
                    return 0;
                auto session = AcquireSession();
                auto admission = AcquireAdmission(V2::Memory::DmaReadContext{
                    V2::Memory::DmaReadClass::Cold, 0, startEpoch });
                if (!session || !admission || !vHandle ||
                    m_cancelPending.load(std::memory_order_acquire))
                    return 0;

                const size_t chunk = (std::min)(kMaxSignatureChunkBytes, size - totalRead);
                DWORD actual = 0;
                const auto readStart = std::chrono::steady_clock::now();
                const bool ok = VMMDLL_MemReadEx(
                    vHandle,
                    PID,
                    address + totalRead,
                    data + totalRead,
                    static_cast<DWORD>(chunk),
                    &actual,
                    VMMDLL_FLAG_NOCACHE) != FALSE && actual == chunk;
                admission.Release();
                Diagnostics::RecordDmaRead(ok, std::chrono::steady_clock::now() - readStart);
                if (!ok)
                    return 0;
                totalRead += actual;
            }
            return totalRead;
        }, [&] { return m_cancelPending.load(std::memory_order_acquire) || m_admission.Epoch() != startEpoch; });
}

/* ------------------------------------------------------------------ */
/*  Direct read                                                        */
/* ------------------------------------------------------------------ */

static constexpr DWORD VMM_READ_FLAGS =
	VMMDLL_FLAG_NOCACHE |
	VMMDLL_FLAG_NOPAGING |
	VMMDLL_FLAG_NOPAGING_IO;

static constexpr size_t kMaxSerializedColdChunkBytes = 32 * 1024;
static constexpr size_t kMaxSerializedColdPrefetchPages = 8; // 8 x 4 KB = 32 KB

bool Memory::Read(uintptr_t address, void* buffer, size_t size) const
{
	if (!buffer || !size || size > MAXDWORD || m_cancelPending.load(std::memory_order_acquire))
	{
		Diagnostics::RecordDmaRead(false, std::chrono::steady_clock::duration::zero());
		return false;
	}

	if (IsSimDma())
	{
		auto session = AcquireSession();
		auto admission = AcquireAdmission();
		const auto start = std::chrono::steady_clock::now();
		if (!session || !admission || m_cancelPending.load(std::memory_order_acquire))
		{
			admission.Release();
			Diagnostics::RecordDmaRead(false, std::chrono::steady_clock::duration::zero());
			return false;
		}
		RuntimeTrace::SdkSpan activity(RuntimeTrace::SdkPhase::DirectRead, address);
		const bool success = m_simClient.Read(static_cast<uint64_t>(address), buffer, size, m_cancelPending, false);
		admission.Release();
		activity.Result(success);
		const auto elapsed = std::chrono::steady_clock::now() - start;
		const auto elapsedUs = std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count();
		if (elapsedUs >= 2000) RuntimeTrace::Emit(RuntimeTrace::SlowRead, elapsedUs, address, size,
			static_cast<uint64_t>(Diagnostics::ScopedDmaCallsite::Current()), nullptr, 0);
		Diagnostics::RecordDmaRead(success, elapsed);
		return success;
	}

	const bool chunkSerializedCold =
		size > kMaxSerializedColdChunkBytes &&
		m_admission.SerializedPriorityMode() &&
		V2::Memory::DmaAdmissionController::CurrentThreadContext().readClass == V2::Memory::DmaReadClass::Cold &&
		m_admission.CurrentThreadNestDepth() == 0;

	if (chunkSerializedCold)
	{
		const int pid = m_currentPid.load(std::memory_order_acquire);
		auto* dst = static_cast<uint8_t*>(buffer);
		size_t offset = 0;
		while (offset < size)
		{
			if (m_cancelPending.load(std::memory_order_acquire))
			{
				Diagnostics::RecordDmaRead(false, std::chrono::steady_clock::duration::zero());
				return false;
			}
			const size_t chunk = (std::min)(kMaxSerializedColdChunkBytes, size - offset);
			auto session = AcquireSession();
			auto admission = AcquireAdmission();
			const auto start = std::chrono::steady_clock::now();
			if (!session || !admission || !vHandle || m_cancelPending.load(std::memory_order_acquire))
			{
				admission.Release();
				Diagnostics::RecordDmaRead(false, std::chrono::steady_clock::duration::zero());
				return false;
			}
			DWORD read_size = 0;
			RuntimeTrace::SdkSpan activity(RuntimeTrace::SdkPhase::DirectRead, address + offset);
			const bool readOk = VMMDLL_MemReadEx(this->vHandle, pid, address + offset,
				dst + offset, static_cast<DWORD>(chunk), &read_size, VMM_READ_FLAGS) != FALSE;
			admission.Release();
			const bool success = readOk && read_size == chunk;
			activity.Result(success);
			const auto elapsed = std::chrono::steady_clock::now() - start;
			const auto elapsedUs = std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count();
			if (elapsedUs >= 2000)
				RuntimeTrace::Emit(RuntimeTrace::SlowRead, elapsedUs, address + offset, chunk,
					static_cast<uint64_t>(Diagnostics::ScopedDmaCallsite::Current()), nullptr, 0);
			Diagnostics::RecordDmaRead(success, elapsed);
			if (!success)
			{
				if (!readOk)
					LOG("[!] Failed to read Memory at 0x%p\n", (void*)(address + offset));
				return false;
			}
			offset += chunk;
		}
		return true;
	}

	auto session = AcquireSession();
	auto admission = AcquireAdmission();
	const auto start = std::chrono::steady_clock::now();
	if (!session || !admission || !vHandle || m_cancelPending.load(std::memory_order_acquire))
	{
		admission.Release();
		Diagnostics::RecordDmaRead(false, std::chrono::steady_clock::duration::zero());
		return false;
	}

	DWORD read_size = 0;
	RuntimeTrace::SdkSpan activity(RuntimeTrace::SdkPhase::DirectRead,address);
	const bool readOk = VMMDLL_MemReadEx(this->vHandle, m_currentPid.load(std::memory_order_acquire), address,
		static_cast<PBYTE>(buffer), static_cast<DWORD>(size),
		&read_size, VMM_READ_FLAGS) != FALSE;
	admission.Release();
	const bool success = readOk && read_size == size;
	activity.Result(success);
	const auto elapsed = std::chrono::steady_clock::now() - start;
	const auto elapsedUs = std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count();
	if(elapsedUs>=2000)RuntimeTrace::Emit(RuntimeTrace::SlowRead,elapsedUs,address,size,
		static_cast<uint64_t>(Diagnostics::ScopedDmaCallsite::Current()),nullptr,0);
	Diagnostics::RecordDmaRead(success, elapsed);

	if (!readOk)
	{
		LOG("[!] Failed to read Memory at 0x%p\n", (void*)address);
		return false;
	}
	return success;
}

bool Memory::ReadForRay(uintptr_t address, void* buffer, size_t size) const
{
	if (!IsSimDma())
		return Read(address, buffer, size);

	if (!buffer || !size || size > MAXDWORD || m_cancelPending.load(std::memory_order_acquire))
	{
		Diagnostics::RecordDmaRead(false, std::chrono::steady_clock::duration::zero());
		return false;
	}
	auto session = AcquireSession();
	V2::Memory::DmaAdmissionController::ScopedContext scope(V2::Memory::DmaReadClass::Ray);
	auto admission = AcquireAdmission();
	const auto start = std::chrono::steady_clock::now();
	if (!session || !admission || m_cancelPending.load(std::memory_order_acquire))
	{
		admission.Release();
		Diagnostics::RecordDmaRead(false, std::chrono::steady_clock::duration::zero());
		return false;
	}

	RuntimeTrace::SdkSpan activity(RuntimeTrace::SdkPhase::DirectRead, address);
	const bool success = m_simClient.Read(static_cast<uint64_t>(address), buffer, size, m_cancelPending, true);
	admission.Release();
	activity.Result(success);
	const auto elapsed = std::chrono::steady_clock::now() - start;
	const auto elapsedUs = std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count();
	if (elapsedUs >= 2000) RuntimeTrace::Emit(RuntimeTrace::SlowRead, elapsedUs, address, size,
		static_cast<uint64_t>(Diagnostics::ScopedDmaCallsite::Current()), nullptr, 0);
	Diagnostics::RecordDmaRead(success, elapsed);
	return success;
}

bool Memory::ReadFreshExact(uintptr_t address, void* buffer, size_t size) const
{
	if (!buffer || !size || size > MAXDWORD || m_cancelPending.load(std::memory_order_acquire))
		return false;

	if (IsSimDma())
	{
		auto session = AcquireSession();
		auto admission = AcquireAdmission();
		const auto start = std::chrono::steady_clock::now();
		if (!session || !admission || m_cancelPending.load(std::memory_order_acquire))
			return false;
		RuntimeTrace::SdkSpan activity(RuntimeTrace::SdkPhase::FreshRead, address);
		const bool success = m_simClient.Read(static_cast<uint64_t>(address), buffer, size, m_cancelPending, false);
		admission.Release();
		activity.Result(success);
		Diagnostics::RecordDmaRead(success, std::chrono::steady_clock::now() - start);
		return success;
	}

	const bool chunkSerializedCold =
		size > kMaxSerializedColdChunkBytes &&
		m_admission.SerializedPriorityMode() &&
		V2::Memory::DmaAdmissionController::CurrentThreadContext().readClass == V2::Memory::DmaReadClass::Cold &&
		m_admission.CurrentThreadNestDepth() == 0;

	if (chunkSerializedCold)
	{
		const int pid = m_currentPid.load(std::memory_order_acquire);
		auto* dst = static_cast<uint8_t*>(buffer);
		size_t offset = 0;
		while (offset < size)
		{
			if (m_cancelPending.load(std::memory_order_acquire))
				return false;
			const size_t chunk = (std::min)(kMaxSerializedColdChunkBytes, size - offset);
			auto session = AcquireSession();
			auto admission = AcquireAdmission();
			const auto start = std::chrono::steady_clock::now();
			if (!session || !admission || !vHandle || m_cancelPending.load(std::memory_order_acquire))
				return false;
			DWORD actual = 0;
			RuntimeTrace::SdkSpan activity(RuntimeTrace::SdkPhase::FreshRead, address + offset);
			const bool success = VMMDLL_MemReadEx(vHandle, pid, address + offset,
				dst + offset, static_cast<DWORD>(chunk), &actual,
				VMMDLL_FLAG_NOCACHE | VMMDLL_FLAG_NOPAGING | VMMDLL_FLAG_NOPAGING_IO) != FALSE && actual == chunk;
			admission.Release();
			activity.Result(success);
			Diagnostics::RecordDmaRead(success, std::chrono::steady_clock::now() - start);
			if (!success)
				return false;
			offset += chunk;
		}
		return true;
	}

	auto session = AcquireSession();
	auto admission = AcquireAdmission();
	const auto start = std::chrono::steady_clock::now();
	if (!session || !admission || !vHandle || m_cancelPending.load(std::memory_order_acquire))
		return false;
	DWORD actual = 0;
	RuntimeTrace::SdkSpan activity(RuntimeTrace::SdkPhase::FreshRead,address);
	const bool success = VMMDLL_MemReadEx(vHandle, m_currentPid.load(std::memory_order_acquire), address,
		static_cast<PBYTE>(buffer), static_cast<DWORD>(size), &actual,
		VMMDLL_FLAG_NOCACHE | VMMDLL_FLAG_NOPAGING | VMMDLL_FLAG_NOPAGING_IO) != FALSE && actual == size;
	admission.Release();
	activity.Result(success);
	Diagnostics::RecordDmaRead(success, std::chrono::steady_clock::now() - start);
	return success;
}

bool Memory::Read(uintptr_t address, void* buffer, size_t size, int pid) const
{
	if (!buffer || !size || size > MAXDWORD || m_cancelPending.load(std::memory_order_acquire))
	{
		Diagnostics::RecordDmaRead(false, std::chrono::steady_clock::duration::zero());
		return false;
	}

	if (IsSimDma())
	{
		auto session = AcquireSession();
		auto admission = AcquireAdmission();
		const auto start = std::chrono::steady_clock::now();
		if (!session || !admission || m_cancelPending.load(std::memory_order_acquire))
		{
			admission.Release();
			Diagnostics::RecordDmaRead(false, std::chrono::steady_clock::duration::zero());
			return false;
		}
		if (pid != 0 && pid != m_currentPid.load(std::memory_order_acquire))
		{
			admission.Release();
			Diagnostics::RecordDmaRead(false, std::chrono::steady_clock::duration::zero());
			return false;
		}
		const bool success = m_simClient.Read(static_cast<uint64_t>(address), buffer, size, m_cancelPending, false);
		admission.Release();
		const auto elapsed = std::chrono::steady_clock::now() - start;
		const auto elapsedUs = std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count();
		if (elapsedUs >= 2000) RuntimeTrace::Emit(RuntimeTrace::SlowRead, elapsedUs, address, size,
			static_cast<uint64_t>(Diagnostics::ScopedDmaCallsite::Current()), nullptr, 0);
		Diagnostics::RecordDmaRead(success, elapsed);
		return success;
	}

	const bool chunkSerializedCold =
		size > kMaxSerializedColdChunkBytes &&
		m_admission.SerializedPriorityMode() &&
		V2::Memory::DmaAdmissionController::CurrentThreadContext().readClass == V2::Memory::DmaReadClass::Cold &&
		m_admission.CurrentThreadNestDepth() == 0;

	if (chunkSerializedCold)
	{
		auto* dst = static_cast<uint8_t*>(buffer);
		size_t offset = 0;
		while (offset < size)
		{
			if (m_cancelPending.load(std::memory_order_acquire))
			{
				Diagnostics::RecordDmaRead(false, std::chrono::steady_clock::duration::zero());
				return false;
			}
			const size_t chunk = (std::min)(kMaxSerializedColdChunkBytes, size - offset);
			auto session = AcquireSession();
			auto admission = AcquireAdmission();
			const auto start = std::chrono::steady_clock::now();
			if (!session || !admission || !vHandle || m_cancelPending.load(std::memory_order_acquire))
			{
				admission.Release();
				Diagnostics::RecordDmaRead(false, std::chrono::steady_clock::duration::zero());
				return false;
			}
			DWORD read_size = 0;
			const bool readOk = VMMDLL_MemReadEx(this->vHandle, pid, address + offset,
				dst + offset, static_cast<DWORD>(chunk), &read_size, VMM_READ_FLAGS) != FALSE;
			admission.Release();
			const bool success = readOk && read_size == chunk;
			const auto elapsed = std::chrono::steady_clock::now() - start;
			const auto elapsedUs = std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count();
			if (elapsedUs >= 2000)
				RuntimeTrace::Emit(RuntimeTrace::SlowRead, elapsedUs, address + offset, chunk,
					static_cast<uint64_t>(Diagnostics::ScopedDmaCallsite::Current()), nullptr, 0);
			Diagnostics::RecordDmaRead(success, elapsed);
			if (!success)
			{
				if (!readOk)
					LOG("[!] Failed to read Memory at 0x%p (PID %d)\n", (void*)(address + offset), pid);
				return false;
			}
			offset += chunk;
		}
		return true;
	}

	auto session = AcquireSession();
	auto admission = AcquireAdmission();
	const auto start = std::chrono::steady_clock::now();
	if (!session || !admission || !vHandle || m_cancelPending.load(std::memory_order_acquire))
	{
		admission.Release();
		Diagnostics::RecordDmaRead(false, std::chrono::steady_clock::duration::zero());
		return false;
	}

	DWORD read_size = 0;
	const bool readOk = VMMDLL_MemReadEx(this->vHandle, pid, address,
		static_cast<PBYTE>(buffer), static_cast<DWORD>(size),
		&read_size, VMM_READ_FLAGS) != FALSE;
	admission.Release();
	const bool success = readOk && read_size == size;
	const auto elapsed = std::chrono::steady_clock::now() - start;
	const auto elapsedUs = std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count();
	if(elapsedUs>=2000)RuntimeTrace::Emit(RuntimeTrace::SlowRead,elapsedUs,address,size,
		static_cast<uint64_t>(Diagnostics::ScopedDmaCallsite::Current()),nullptr,0);
	Diagnostics::RecordDmaRead(success, elapsed);

	if (!readOk)
	{
		LOG("[!] Failed to read Memory at 0x%p (PID %d)\n", (void*)address, pid);
		return false;
	}
	return success;
}

/* ------------------------------------------------------------------ */
/*  Direct write                                                       */
/* ------------------------------------------------------------------ */

bool Memory::Write(uintptr_t address, const void* buffer, size_t size) const
{
#ifdef UNLEASHED_OBSERVATION_ONLY
    return false;
#endif
	if (IsStaticSource() || !buffer || size == 0 || size > MAXDWORD ||
		m_cancelPending.load(std::memory_order_acquire))
		return false;
	auto session = AcquireSession();
	V2::Memory::DmaAdmissionController::ScopedContext scope(V2::Memory::DmaReadClass::Control);
	auto admission = AcquireAdmission();
	if (!session || !admission || m_cancelPending.load(std::memory_order_acquire))
		return false;
	if (IsSimDma())
		return m_simClient.Write(static_cast<uint64_t>(address), buffer, size, m_cancelPending);
	if (!vHandle)
		return false;

	if (!VMMDLL_MemWrite(this->vHandle, m_currentPid.load(std::memory_order_acquire), address,
		reinterpret_cast<PBYTE>(const_cast<void*>(buffer)),
		static_cast<DWORD>(size)))
	{
		LOG("[!] Failed to write Memory at 0x%p\n", (void*)address);
		return false;
	}
	return true;
}

bool Memory::Write(uintptr_t address, const void* buffer, size_t size, int pid) const
{
#ifdef UNLEASHED_OBSERVATION_ONLY
    return false;
#endif
	if (IsStaticSource() || !buffer || size == 0 || size > MAXDWORD ||
		m_cancelPending.load(std::memory_order_acquire))
		return false;
	auto session = AcquireSession();
	V2::Memory::DmaAdmissionController::ScopedContext scope(V2::Memory::DmaReadClass::Control);
	auto admission = AcquireAdmission();
	if (!session || !admission || m_cancelPending.load(std::memory_order_acquire))
		return false;
	if (IsSimDma())
	{
		if (pid != 0 && pid != m_currentPid.load(std::memory_order_acquire))
			return false;
		return m_simClient.Write(static_cast<uint64_t>(address), buffer, size, m_cancelPending);
	}
	if (!vHandle)
		return false;

	if (!VMMDLL_MemWrite(this->vHandle, pid, address,
		reinterpret_cast<PBYTE>(const_cast<void*>(buffer)),
		static_cast<DWORD>(size)))
	{
		LOG("[!] Failed to write Memory at 0x%p (PID %d)\n", reinterpret_cast<void*>(address), pid);
		return false;
	}
	return true;
}

/* ------------------------------------------------------------------ */
/*  Cache prefetch                                                     */
/* ------------------------------------------------------------------ */

bool Memory::PrefetchPages(const std::vector<uint64_t>& pageAddresses, int pid) const
{
	if (m_cancelPending.load(std::memory_order_acquire))
		return false;
	if (pageAddresses.empty())
		return true;

	if (pid == 0)
		pid = m_currentPid.load(std::memory_order_acquire);
	if (pid == 0)
	{
		Diagnostics::RecordDmaRead(false, std::chrono::steady_clock::duration::zero());
		return false;
	}

	if (IsSimDma())
	{
		auto session = AcquireSession();
		auto admission = AcquireAdmission();
		if (!session || !admission || m_cancelPending.load(std::memory_order_acquire))
			return false;
		const auto start = std::chrono::steady_clock::now();
		const bool ok = (pid == m_currentPid.load(std::memory_order_acquire)) &&
			m_simClient.CheckAttachedAlive();
		admission.Release();
		Diagnostics::RecordDmaRead(ok, std::chrono::steady_clock::now() - start);
		return ok;
	}

	const bool chunkSerializedCold =
		pageAddresses.size() > kMaxSerializedColdPrefetchPages &&
		m_admission.SerializedPriorityMode() &&
		V2::Memory::DmaAdmissionController::CurrentThreadContext().readClass == V2::Memory::DmaReadClass::Cold &&
		m_admission.CurrentThreadNestDepth() == 0;

	if (chunkSerializedCold)
	{
		size_t offset = 0;
		bool allOk = true;
		while (offset < pageAddresses.size())
		{
			if (m_cancelPending.load(std::memory_order_acquire))
				return false;
			const size_t batchCount = (std::min)(kMaxSerializedColdPrefetchPages, pageAddresses.size() - offset);
			auto session = AcquireSession();
			auto admission = AcquireAdmission();
			if (!session || !admission || !vHandle || m_cancelPending.load(std::memory_order_acquire))
			{
				admission.Release();
				Diagnostics::RecordDmaRead(false, std::chrono::steady_clock::duration::zero());
				return false;
			}
			const auto start = std::chrono::steady_clock::now();
			const bool ok = VMMDLL_MemPrefetchPages(
				this->vHandle,
				pid,
				const_cast<PULONG64>(pageAddresses.data() + offset),
				static_cast<DWORD>(batchCount)) != FALSE;
			admission.Release();
			Diagnostics::RecordDmaRead(ok, std::chrono::steady_clock::now() - start);
			allOk &= ok;
			offset += batchCount;
		}
		return allOk;
	}

	auto session = AcquireSession();
	auto admission = AcquireAdmission();
	if (!session || !admission || !vHandle || m_cancelPending.load(std::memory_order_acquire))
		return false;

	const auto start = std::chrono::steady_clock::now();
	const DWORD count = static_cast<DWORD>((std::min)(
		pageAddresses.size(),
		static_cast<size_t>((std::numeric_limits<DWORD>::max)())));
	const bool ok = VMMDLL_MemPrefetchPages(
		this->vHandle,
		pid,
		const_cast<PULONG64>(pageAddresses.data()),
		count) != FALSE;
	admission.Release();
	Diagnostics::RecordDmaRead(ok, std::chrono::steady_clock::now() - start);
	return ok;
}

/* ------------------------------------------------------------------ */
/*  Scatter read                                                       */
/* ------------------------------------------------------------------ */

std::shared_ptr<Memory::ScatterState> Memory::FindScatterHandle(VMMDLL_SCATTER_HANDLE handle) const
{
    std::lock_guard<std::mutex> lock(m_scatterMutex);
    const auto it=m_scatterHandles.find(handle);
    return it==m_scatterHandles.end()?nullptr:it->second;
}

VMMDLL_SCATTER_HANDLE Memory::CreateScatterHandle() const
{
    return CreateScatterHandle(m_currentPid.load(std::memory_order_acquire));
}

VMMDLL_SCATTER_HANDLE Memory::CreateScatterHandle(int pid) const
{
    auto session=AcquireSession();
    if(!session || m_cancelPending.load(std::memory_order_acquire))return nullptr;
    auto state=std::make_shared<ScatterState>();
    if(IsSimDma()) {
        if(!m_simClient.IsInitialized() || m_cancelPending.load(std::memory_order_acquire) || !SessionActivity().admissionOpen)return nullptr;
        state->simMode=true;
        std::lock_guard<std::mutex> lock(m_scatterMutex);
        if(m_nextScatterToken==0)return nullptr;
        const auto token=reinterpret_cast<VMMDLL_SCATTER_HANDLE>(m_nextScatterToken++);
        m_scatterHandles.emplace(token,std::move(state));
        return token;
    }
    if(!vHandle)return nullptr;
    RuntimeTrace::SdkSpan activity(RuntimeTrace::SdkPhase::ScatterCreate);
    state->native=VMMDLL_Scatter_Initialize(vHandle,pid,VMMDLL_FLAG_NOCACHE);
    activity.Result(state->native!=nullptr);
    if(!state->native || m_cancelPending.load(std::memory_order_acquire) || !SessionActivity().admissionOpen)return nullptr;
    std::lock_guard<std::mutex> lock(m_scatterMutex);
    if(m_nextScatterToken==0)return nullptr;
    const auto token=reinterpret_cast<VMMDLL_SCATTER_HANDLE>(m_nextScatterToken++);
    m_scatterHandles.emplace(token,std::move(state));
    return token;
}

void Memory::CloseScatterHandle(VMMDLL_SCATTER_HANDLE handle)
{
    auto session=AcquireSession();
    if(!session || !handle)return;
    std::shared_ptr<ScatterState> state;
    {
        std::lock_guard<std::mutex> lock(m_scatterMutex);
        const auto it=m_scatterHandles.find(handle);
        if(it==m_scatterHandles.end())return;
        state=it->second;m_scatterHandles.erase(it);
    }
    std::lock_guard<std::mutex> callLock(state->mutex);
    state->closed=true;
    state->simRequests.clear();
    if(state->native)VMMDLL_Scatter_CloseHandle(std::exchange(state->native,nullptr));
}

bool Memory::AddScatterReadRequest(VMMDLL_SCATTER_HANDLE handle,uint64_t address,void* buffer,size_t size)
{
    return AddScatterReadRequest(handle,address,buffer,size,nullptr);
}

bool Memory::AddScatterReadRequest(VMMDLL_SCATTER_HANDLE handle,uint64_t address,void* buffer,size_t size,DWORD* bytesRead)
{
    if(bytesRead)*bytesRead=0;
    auto session=AcquireSession();
    if(!session || !handle || m_cancelPending.load(std::memory_order_acquire))return false;
    auto state=FindScatterHandle(handle);if(!state)return false;
    const auto started=RuntimeTrace::NowUs();
    std::lock_guard<std::mutex> callLock(state->mutex);
    const auto waited=RuntimeTrace::NowUs()-started;
    if(waited>=1000)RuntimeTrace::Emit(RuntimeTrace::ReadWait,waited,reinterpret_cast<uint64_t>(handle));
    if(state->closed || m_cancelPending.load(std::memory_order_acquire) || !SessionActivity().admissionOpen)return false;
    if(state->simMode) {
        if(!buffer || size==0 || size>MAXDWORD)return false;
        state->simRequests.push_back(SimDmaClient::ScatterReq{ address, buffer, size, bytesRead });
        return true;
    }
    if(!state->native)return false;
    return VMMDLL_Scatter_PrepareEx(state->native,address,size,static_cast<PBYTE>(buffer),bytesRead)!=FALSE;
}

bool Memory::ExecuteReadScatter(VMMDLL_SCATTER_HANDLE handle,int pid)
{
    auto session=AcquireSession();
    auto admission=AcquireAdmission();
    if(!session || !admission || !handle || m_cancelPending.load(std::memory_order_acquire)) {
        Diagnostics::RecordDmaRead(false,std::chrono::steady_clock::duration::zero());return false;
    }
    auto state=FindScatterHandle(handle);if(!state)return false;
    const auto started=RuntimeTrace::NowUs();
    std::lock_guard<std::mutex> callLock(state->mutex);
    const auto waited=RuntimeTrace::NowUs()-started;
    if(waited>=1000)RuntimeTrace::Emit(RuntimeTrace::ReadWait,waited,reinterpret_cast<uint64_t>(handle));
    if(state->simMode) {
        std::vector<SimDmaClient::ScatterReq> batch;
        batch.swap(state->simRequests); // Auto-clear unconditionally after execute/abort.
        if(state->closed || m_cancelPending.load(std::memory_order_acquire) || !SessionActivity().admissionOpen) {
            for(const auto& req : batch) if(req.bytesRead)*req.bytesRead=0;
            admission.Release();
            Diagnostics::RecordDmaRead(false,std::chrono::steady_clock::duration::zero());
            return false;
        }
        if(pid==0)pid=m_currentPid.load(std::memory_order_acquire);
        if(pid!=0 && pid!=m_currentPid.load(std::memory_order_acquire)) {
            for(const auto& req : batch) if(req.bytesRead)*req.bytesRead=0;
            admission.Release();
            Diagnostics::RecordDmaRead(false,std::chrono::steady_clock::duration::zero());
            return false;
        }
        const auto start=std::chrono::steady_clock::now();
        const bool executeOk=[&] {
            RuntimeTrace::SdkSpan activity(RuntimeTrace::SdkPhase::ScatterExecute,reinterpret_cast<uint64_t>(handle));
            const bool ok=m_simClient.ExecuteScatter(batch,m_cancelPending);activity.Result(ok);return ok;
        }();
        admission.Release();
        const auto elapsed=std::chrono::steady_clock::now()-start;
        const auto elapsedUs=std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count();
        if(elapsedUs>=2000)RuntimeTrace::Emit(RuntimeTrace::SlowRead,elapsedUs,0,0,static_cast<uint64_t>(Diagnostics::ScopedDmaCallsite::Current()),nullptr,0);
        Diagnostics::RecordDmaRead(executeOk,elapsed);
        return executeOk;
    }
    if(state->closed || !state->native || m_cancelPending.load(std::memory_order_acquire) || !SessionActivity().admissionOpen)return false;
    const auto native=state->native;
    if(pid==0)pid=m_currentPid.load(std::memory_order_acquire);
    const auto start=std::chrono::steady_clock::now();
    const bool executeOk=[&] {
        RuntimeTrace::SdkSpan activity(RuntimeTrace::SdkPhase::ScatterExecute,reinterpret_cast<uint64_t>(handle));
        const bool ok=VMMDLL_Scatter_ExecuteRead(native)!=FALSE;activity.Result(ok);return ok;
    }();
    // Even a cancelled in-flight execute must clear its original buffers safely
    // while both session and admission tickets remain held (INV-000 drain barrier).
    const bool clearOk=[&] {
        RuntimeTrace::SdkSpan activity(RuntimeTrace::SdkPhase::ScatterClear,reinterpret_cast<uint64_t>(handle));
        const bool ok=VMMDLL_Scatter_Clear(native,pid,VMMDLL_FLAG_NOCACHE)!=FALSE;activity.Result(ok);return ok;
    }();
    admission.Release();
    const auto elapsed=std::chrono::steady_clock::now()-start;
    const auto elapsedUs=std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count();
    if(elapsedUs>=2000)RuntimeTrace::Emit(RuntimeTrace::SlowRead,elapsedUs,0,0,static_cast<uint64_t>(Diagnostics::ScopedDmaCallsite::Current()),nullptr,0);
    Diagnostics::RecordDmaRead(executeOk && clearOk,elapsed);
    return executeOk && clearOk;
}

bool Memory::ClearScatterHandle(VMMDLL_SCATTER_HANDLE handle, int pid)
{
    // VMMDLL_Scatter_Clear does zero DMA I/O (only releases SDK-queued local buffer pointers).
    // Allow clearing even when m_cancelPending is true so callers can safely release stack
    // pointers before unwinding; session lease + scatter handle table protect handle lifetime.
    auto session = AcquireSession();
    if (!session || !handle)
        return false;
    auto state = FindScatterHandle(handle);
    if (!state)
        return false;
    std::lock_guard<std::mutex> callLock(state->mutex);
    if (state->simMode) {
        state->simRequests.clear();
        return true;
    }
    if (!vHandle || !state->native)
        return false;
    if (pid == 0)
        pid = m_currentPid.load(std::memory_order_acquire);
    RuntimeTrace::SdkSpan activity(RuntimeTrace::SdkPhase::ScatterClear, reinterpret_cast<uint64_t>(handle));
    const bool ok = VMMDLL_Scatter_Clear(state->native, pid, VMMDLL_FLAG_NOCACHE) != FALSE;
    activity.Result(ok);
    return ok;
}

/* ------------------------------------------------------------------ */
/*  Export table                                                       */
/* ------------------------------------------------------------------ */

uintptr_t Memory::GetExportTableAddress(std::string import,
	std::string process, std::string module)
{
	auto session = AcquireSession();
	if (!session || !vHandle)
		return 0;
	PVMMDLL_MAP_EAT eat_map = NULL;
	PVMMDLL_MAP_EATENTRY export_entry = NULL;
	bool result = VMMDLL_Map_GetEATU(this->vHandle,
		this->GetPidFromName(process),
		const_cast<LPSTR>(module.c_str()), &eat_map);
	if (!result)
	{
		LOG("[!] Failed to get Export Table\n");
		return 0;
	}

	if (eat_map->dwVersion != VMMDLL_MAP_EAT_VERSION)
	{
		VMMDLL_MemFree(eat_map);
		LOG("[!] Invalid VMM Map Version\n");
		return 0;
	}

	uintptr_t addr = 0;
	for (DWORD i = 0; i < eat_map->cMap; i++)
	{
		export_entry = eat_map->pMap + i;
		if (strcmp(export_entry->uszFunction, import.c_str()) == 0)
		{
			addr = export_entry->vaFunction;
			break;
		}
	}

	VMMDLL_MemFree(eat_map);
	return addr;
}

/* ------------------------------------------------------------------ */
/*  Import table                                                       */
/* ------------------------------------------------------------------ */

uintptr_t Memory::GetImportTableAddress(std::string import,
	std::string process, std::string module)
{
	auto session = AcquireSession();
	if (!session || !vHandle)
		return 0;
	PVMMDLL_MAP_IAT iat_map = NULL;
	PVMMDLL_MAP_IATENTRY import_entry = NULL;
	bool result = VMMDLL_Map_GetIATU(this->vHandle,
		this->GetPidFromName(process),
		const_cast<LPSTR>(module.c_str()), &iat_map);
	if (!result)
	{
		LOG("[!] Failed to get Import Table\n");
		return 0;
	}

	if (iat_map->dwVersion != VMMDLL_MAP_IAT_VERSION)
	{
		VMMDLL_MemFree(iat_map);
		LOG("[!] Invalid VMM Map Version\n");
		return 0;
	}

	uintptr_t addr = 0;
	for (DWORD i = 0; i < iat_map->cMap; i++)
	{
		import_entry = iat_map->pMap + i;
		if (strcmp(import_entry->uszFunction, import.c_str()) == 0)
		{
			addr = import_entry->vaFunction;
			break;
		}
	}

	VMMDLL_MemFree(iat_map);
	return addr;
}
