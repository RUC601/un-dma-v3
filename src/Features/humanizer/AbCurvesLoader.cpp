#include "Features/humanizer/AbCurvesLoader.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <cstdio>
#include <filesystem>
#include <vector>

namespace OW::Humanizer {

namespace {

std::wstring Utf8ToWide(const std::string& utf8)
{
    if (utf8.empty())
        return {};
    const int len = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (len <= 0)
        return {};
    std::wstring out(static_cast<std::size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), len);
    return out;
}

std::string WideToUtf8(const std::wstring& wide)
{
    if (wide.empty())
        return {};
    const int len = WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    if (len <= 0)
        return {};
    std::string out(static_cast<std::size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), out.data(), len, nullptr, nullptr);
    return out;
}

std::wstring ExecutableDirectoryWide()
{
    std::wstring buf(MAX_PATH, L'\0');
    for (;;) {
        const DWORD written = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (written == 0)
            return {};
        if (written < buf.size() - 1) {
            buf.resize(written);
            break;
        }
        buf.resize(buf.size() * 2);
    }
    const std::filesystem::path exePath(buf);
    return exePath.parent_path().wstring();
}

template <typename Fn>
bool BindSymbol(HMODULE mod, const char* name, Fn& out, bool required, std::string& missingList)
{
    const FARPROC proc = GetProcAddress(mod, name);
    out = reinterpret_cast<Fn>(proc);
    if (!out && required) {
        if (!missingList.empty())
            missingList += ", ";
        missingList += name;
        return false;
    }
    return true;
}

} // namespace

AbCurvesLoader::~AbCurvesLoader()
{
    Unload();
}

std::string AbCurvesLoader::DefaultDllPlacementPath()
{
    const std::wstring dir = ExecutableDirectoryWide();
    if (dir.empty())
        return "abcurves.dll";
    const std::filesystem::path p = std::filesystem::path(dir) / L"abcurves.dll";
    return WideToUtf8(p.wstring());
}

void AbCurvesLoader::Unload()
{
    if (moduleHandle_) {
        FreeLibrary(static_cast<HMODULE>(moduleHandle_));
        moduleHandle_ = nullptr;
    }
    valid_ = false;
    plannerApiReady_ = false;
    rendererApiReady_ = false;
    api_ = {};
    versionInfo_ = {};
    loadedPath_.clear();
}

bool AbCurvesLoader::Load(const std::string& explicitDllPath)
{
    Unload();
    lastError_.clear();

    std::vector<std::wstring> candidates;
    if (!explicitDllPath.empty()) {
        candidates.push_back(Utf8ToWide(explicitDllPath));
    } else {
        const std::wstring exeDir = ExecutableDirectoryWide();
        if (!exeDir.empty())
            candidates.push_back((std::filesystem::path(exeDir) / L"abcurves.dll").wstring());
        candidates.push_back(L"abcurves.dll");
    }

    HMODULE loaded = nullptr;
    std::wstring resolvedPath;
    DWORD lastWinErr = 0;

    for (const auto& candidate : candidates) {
        if (candidate.empty())
            continue;
        loaded = LoadLibraryW(candidate.c_str());
        if (loaded) {
            resolvedPath = candidate;
            break;
        }
        lastWinErr = GetLastError();
    }

    if (!loaded) {
        char msg[256] = {};
        std::snprintf(msg, sizeof(msg),
            "abcurves.dll not found (Win32 error %lu). Place abcurves.dll next to UNDMA_V3.exe; falling back to traditional smoothers.",
            static_cast<unsigned long>(lastWinErr));
        lastError_ = msg;
        return false;
    }

    // Resolve actual loaded module path for diagnostics/UI.
    std::wstring actualPath(MAX_PATH, L'\0');
    const DWORD pathLen = GetModuleFileNameW(loaded, actualPath.data(), static_cast<DWORD>(actualPath.size()));
    if (pathLen > 0 && pathLen < actualPath.size()) {
        actualPath.resize(pathLen);
        loadedPath_ = WideToUtf8(actualPath);
    } else {
        loadedPath_ = WideToUtf8(resolvedPath);
    }

    AbCurvesFunctionTable table{};
    std::string missingCore;
    std::string missingPlanner;
    std::string missingRenderer;

    bool coreOk = true;
    coreOk &= BindSymbol(loaded, "abc_get_version", table.get_version, true, missingCore);
    coreOk &= BindSymbol(loaded, "abc_check_abi", table.check_abi, true, missingCore);
    coreOk &= BindSymbol(loaded, "abc_status_message", table.status_message, true, missingCore);
    coreOk &= BindSymbol(loaded, "abc_last_error", table.last_error, true, missingCore);

    bool plannerOk = true;
    BindSymbol(loaded, "abc_model_load", table.model_load, false, missingPlanner);
    plannerOk &= BindSymbol(loaded, "abc_model_load_embedded", table.model_load_embedded, true, missingPlanner);
    BindSymbol(loaded, "abc_model_get_info", table.model_get_info, false, missingPlanner);
    plannerOk &= BindSymbol(loaded, "abc_model_release", table.model_release, true, missingPlanner);

    plannerOk &= BindSymbol(loaded, "abc_planner_options_init", table.planner_options_init, true, missingPlanner);
    plannerOk &= BindSymbol(loaded, "abc_planner_create", table.planner_create, true, missingPlanner);
    plannerOk &= BindSymbol(loaded, "abc_planner_destroy", table.planner_destroy, true, missingPlanner);
    plannerOk &= BindSymbol(loaded, "abc_planner_reset", table.planner_reset, true, missingPlanner);
    BindSymbol(loaded, "abc_planner_reset_session", table.planner_reset_session, false, missingPlanner);
    plannerOk &= BindSymbol(loaded, "abc_planner_reinitialize", table.planner_reinitialize, true, missingPlanner);
    plannerOk &= BindSymbol(loaded, "abc_prepare_history", table.prepare_history, true, missingPlanner);

    plannerOk &= BindSymbol(loaded, "abc_segment_options_init", table.segment_options_init, true, missingPlanner);
    plannerOk &= BindSymbol(loaded, "abc_segment_create", table.segment_create, true, missingPlanner);
    plannerOk &= BindSymbol(loaded, "abc_segment_destroy", table.segment_destroy, true, missingPlanner);
    plannerOk &= BindSymbol(loaded, "abc_segment_submit_observation", table.segment_submit_observation, true, missingPlanner);
    BindSymbol(loaded, "abc_segment_required_capacity", table.segment_required_capacity, false, missingPlanner);
    plannerOk &= BindSymbol(loaded, "abc_segment_next", table.segment_next, true, missingPlanner);
    BindSymbol(loaded, "abc_segment_get_state", table.segment_get_state, false, missingPlanner);
    plannerOk &= BindSymbol(loaded, "abc_segment_reset_session", table.segment_reset_session, true, missingPlanner);
    BindSymbol(loaded, "abc_segment_clear_pending_observations", table.segment_clear_pending_observations, false, missingPlanner);

    bool rendererOk = true;
    BindSymbol(loaded, "abc_renderer_create", table.renderer_create, false, missingRenderer);
    rendererOk &= BindSymbol(loaded, "abc_renderer_create_embedded", table.renderer_create_embedded, true, missingRenderer);
    rendererOk &= BindSymbol(loaded, "abc_renderer_destroy", table.renderer_destroy, true, missingRenderer);
    rendererOk &= BindSymbol(loaded, "abc_renderer_set_profile", table.renderer_set_profile, true, missingRenderer);
    rendererOk &= BindSymbol(loaded, "abc_renderer_reset", table.renderer_reset, true, missingRenderer);
    rendererOk &= BindSymbol(loaded, "abc_renderer_step", table.renderer_step, true, missingRenderer);
    BindSymbol(loaded, "abc_renderer_step_batch", table.renderer_step_batch, false, missingRenderer);
    BindSymbol(loaded, "abc_segment_render", table.segment_render, false, missingRenderer);

    if (!coreOk) {
        lastError_ = "abcurves.dll missing required core C ABI exports: " + missingCore;
        FreeLibrary(loaded);
        loadedPath_.clear();
        return false;
    }

    if (!plannerOk && !rendererOk) {
        lastError_ = "abcurves.dll missing both planner (" + missingPlanner +
                     ") and renderer (" + missingRenderer + ") C ABI exports";
        FreeLibrary(loaded);
        loadedPath_.clear();
        return false;
    }

    const Abi::abc_status abiStatus = table.check_abi(Abi::kAbiMajor, Abi::kAbiMinMinor);
    if (abiStatus != Abi::ABC_OK) {
        lastError_ = std::string("abcurves.dll ABI check failed: ") +
            (table.last_error ? table.last_error() : "incompatible version");
        FreeLibrary(loaded);
        loadedPath_.clear();
        return false;
    }

    Abi::abc_version_info info{};
    info.struct_size = sizeof(info);
    const Abi::abc_status verStatus = table.get_version(&info);
    if (verStatus != Abi::ABC_OK) {
        lastError_ = std::string("abc_get_version failed: ") +
            (table.last_error ? table.last_error() : "unknown error");
        FreeLibrary(loaded);
        loadedPath_.clear();
        return false;
    }

    if (info.capabilities != 0u) {
        if ((info.capabilities & Abi::ABC_CAP_PLANNER) == 0u)
            plannerOk = false;
        if ((info.capabilities & Abi::ABC_CAP_RENDERER) == 0u)
            rendererOk = false;
    }

    if (!plannerOk && !rendererOk) {
        lastError_ = "abcurves.dll reports neither ABC_CAP_PLANNER nor ABC_CAP_RENDERER capability";
        FreeLibrary(loaded);
        loadedPath_.clear();
        return false;
    }

    if (info.vec2_size != sizeof(Abi::abc_vec2) ||
        info.report_size != sizeof(Abi::abc_report)) {
        lastError_ = "abcurves.dll core struct layout size mismatch with AbCurvesAbi.hpp";
        FreeLibrary(loaded);
        loadedPath_.clear();
        return false;
    }

    if (plannerOk &&
        (info.sample_size != sizeof(Abi::abc_sample) ||
         info.options_size != sizeof(Abi::abc_planner_options))) {
        plannerOk = false;
        if (!rendererOk) {
            lastError_ = "abcurves.dll planner struct layout size mismatch with AbCurvesAbi.hpp";
            FreeLibrary(loaded);
            loadedPath_.clear();
            return false;
        }
    }

    moduleHandle_ = static_cast<void*>(loaded);
    api_ = table;
    versionInfo_ = info;
    plannerApiReady_ = plannerOk;
    rendererApiReady_ = rendererOk;
    valid_ = true;
    return true;
}

} // namespace OW::Humanizer
