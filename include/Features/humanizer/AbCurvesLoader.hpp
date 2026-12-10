#pragma once

#include <cstdint>
#include <string>

#include "Features/humanizer/AbCurvesAbi.hpp"

namespace OW::Humanizer {

struct AbCurvesFunctionTable {
    Abi::FnGetVersion get_version = nullptr;
    Abi::FnCheckAbi check_abi = nullptr;
    Abi::FnStatusMessage status_message = nullptr;
    Abi::FnLastError last_error = nullptr;

    Abi::FnModelLoad model_load = nullptr;
    Abi::FnModelLoadEmbedded model_load_embedded = nullptr;
    Abi::FnModelGetInfo model_get_info = nullptr;
    Abi::FnModelRelease model_release = nullptr;

    Abi::FnPlannerOptionsInit planner_options_init = nullptr;
    Abi::FnPlannerCreate planner_create = nullptr;
    Abi::FnPlannerDestroy planner_destroy = nullptr;
    Abi::FnPlannerReset planner_reset = nullptr;
    Abi::FnPlannerResetSession planner_reset_session = nullptr;
    Abi::FnPlannerReinitialize planner_reinitialize = nullptr;
    Abi::FnPrepareHistory prepare_history = nullptr;

    Abi::FnSegmentOptionsInit segment_options_init = nullptr;
    Abi::FnSegmentCreate segment_create = nullptr;
    Abi::FnSegmentDestroy segment_destroy = nullptr;
    Abi::FnSegmentSubmitObservation segment_submit_observation = nullptr;
    Abi::FnSegmentRequiredCapacity segment_required_capacity = nullptr;
    Abi::FnSegmentNext segment_next = nullptr;
    Abi::FnSegmentGetState segment_get_state = nullptr;
    Abi::FnSegmentResetSession segment_reset_session = nullptr;
    Abi::FnSegmentClearPendingObservations segment_clear_pending_observations = nullptr;

    Abi::FnRendererCreate renderer_create = nullptr;
    Abi::FnRendererCreateEmbedded renderer_create_embedded = nullptr;
    Abi::FnRendererDestroy renderer_destroy = nullptr;
    Abi::FnRendererSetProfile renderer_set_profile = nullptr;
    Abi::FnRendererReset renderer_reset = nullptr;
    Abi::FnRendererStep renderer_step = nullptr;
    Abi::FnRendererStepBatch renderer_step_batch = nullptr;
    Abi::FnSegmentRender segment_render = nullptr;
};

// Dynamic runtime loader for `abcurves.dll` via `LoadLibraryW`/`GetProcAddress`.
// Zero hard link dependency: `UNDMA_V3.exe` always builds and runs cleanly
// even when `abcurves.dll` is not placed next to the executable.
class AbCurvesLoader {
public:
    AbCurvesLoader() = default;
    ~AbCurvesLoader();

    AbCurvesLoader(const AbCurvesLoader&) = delete;
    AbCurvesLoader& operator=(const AbCurvesLoader&) = delete;

    // Attempts to load `abcurves.dll` from:
    //   1. `explicitDllPath` (if non-empty)
    //   2. Executable directory (`<exe_dir>/abcurves.dll`)
    //   3. Current working directory (`./abcurves.dll`)
    // Validates C ABI compatibility (major == 1, minor >= 4) and binds core ABI
    // plus decoupled planner (`ABC_CAP_PLANNER`) and renderer (`ABC_CAP_RENDERER`)
    // symbol groups independently. Succeeds if core ABI and at least one group bind.
    bool Load(const std::string& explicitDllPath = {});
    void Unload();

    bool IsLoaded() const noexcept { return moduleHandle_ != nullptr && valid_; }
    bool HasPlannerApi() const noexcept { return IsLoaded() && plannerApiReady_; }
    bool HasRendererApi() const noexcept { return IsLoaded() && rendererApiReady_; }
    const AbCurvesFunctionTable& Api() const noexcept { return api_; }
    const Abi::abc_version_info& VersionInfo() const noexcept { return versionInfo_; }
    const std::string& LoadedPath() const noexcept { return loadedPath_; }
    const std::string& LastError() const noexcept { return lastError_; }

    // Resolves default placement path next to current executable (`<exe_dir>\abcurves.dll`).
    static std::string DefaultDllPlacementPath();

private:
    void* moduleHandle_ = nullptr; // HMODULE stored opaquely to keep header Windows.h-free
    bool valid_ = false;
    bool plannerApiReady_ = false;
    bool rendererApiReady_ = false;
    AbCurvesFunctionTable api_{};
    Abi::abc_version_info versionInfo_{};
    std::string loadedPath_;
    std::string lastError_;
};

} // namespace OW::Humanizer
