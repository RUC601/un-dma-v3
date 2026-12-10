cmake_minimum_required(VERSION 3.25)

project(UnleashedV3 VERSION 3.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

option(UNLEASHED_TEST_SERVER "Build the optional localhost read-only test server" ON)
option(UNLEASHED_OBSERVATION_ONLY "Disable physical output and target writes for visual validation" OFF)
option(UNLEASHED_ENABLE_TESTS "Build offline V3 self-tests, Scenario V3 tests, and Phase A+ tests" OFF)
set(UNLEASHED_TEST_ROOT "" CACHE PATH "Path to the isolated V3 self-test root under 04_SCENARIO/un-dma-v3/tests")
# UniCore ray backend. The SDK is a local build artifact, not a package dependency; the
# product now owns the backend, so a missing SDK is a configuration error instead of a
# silently dropped feature.
set(UNICORN_DIR "${CMAKE_SOURCE_DIR}/vendor/unicorn"
    CACHE PATH "Unicorn 2.x MSVC x64 SDK")
foreach(required
        "${UNICORN_DIR}/include/unicorn/unicorn.h"
        "${UNICORN_DIR}/lib/unicorn-import.lib"
        "${UNICORN_DIR}/bin/unicorn.dll")
    if(NOT EXISTS "${required}")
        message(FATAL_ERROR "UniCore ray backend dependency missing: ${required}")
    endif()
endforeach()

# Intel Embree 4 CPU ray backend (pure CPU SIMD/TBB, zero GPU dependency) for Mode 3 HybridEmbree.
set(EMBREE_DIR "${CMAKE_SOURCE_DIR}/vendor/embree"
    CACHE PATH "Intel Embree 4.x Windows x64 CPU SDK")
foreach(required
        "${EMBREE_DIR}/include/embree4/rtcore.h"
        "${EMBREE_DIR}/lib/embree4.lib"
        "${EMBREE_DIR}/bin/embree4.dll"
        "${EMBREE_DIR}/bin/tbb12.dll"
        "${EMBREE_DIR}/bin/tbbmalloc.dll")
    if(NOT EXISTS "${required}")
        message(FATAL_ERROR "Embree CPU ray backend dependency missing: ${required}")
    endif()
endforeach()

enable_testing()
# Product modules are shared by the bounded offline checks.
include_directories("${CMAKE_SOURCE_DIR}/src")

if(MSVC)
    add_compile_options(/utf-8 /MP8)
endif()

# ============================================================================
# ImGui source files
# ============================================================================

set(IMGUI_SOURCES
    vendor/imgui/imgui.cpp
    vendor/imgui/imgui_draw.cpp
    vendor/imgui/imgui_tables.cpp
    vendor/imgui/imgui_widgets.cpp
    vendor/imgui/backends/imgui_impl_win32.cpp
    vendor/imgui/backends/imgui_impl_dx11.cpp
)

# ============================================================================
# Game / Engine source files
# ============================================================================

set(GAME_HEADERS
    include/resource.h
    include/Game/AbilityIcons.hpp
    include/Game/AimArchitecture.hpp
    include/Game/AimSmoothingTiming.hpp
    include/Game/Decrypt.hpp
    include/Game/Entity.hpp
    include/Game/EntityRosterPolicy.hpp
    include/Game/HeroGeometrySpec.hpp
    include/Game/HeroProfileSwitch.hpp
    include/Game/HeroPerkLookupSeed.hpp
    include/Game/HeroPerkRuntime.hpp
    include/Game/HeroPerks.hpp
    include/Game/HeroSkills.hpp
    include/Game/IntentEngine.hpp
    include/output/InputOrchestrator.hpp
    include/Game/LeadPrediction.hpp
    include/Game/SimulationClock.hpp
    include/Game/Extrapolation.hpp
    include/Game/ExtrapolationRuntime.hpp
    include/Game/Offsets.hpp
    include/Game/EngineTrace.hpp
    include/Game/EngineTrace/SimTraceBackend.hpp
    include/Game/EmbreeWorldScene.hpp
    include/Game/HybridRayConfluence.hpp
    include/Game/PreAimState.hpp
    include/Game/TrajectoryRayPlanner.hpp
    include/Game/V3Raycast.hpp
    include/Game/RayDecision.hpp
    include/Game/RayQueryBroker.hpp
    include/Game/RayRuntime.hpp
    include/Game/Overwatch.hpp
    include/Game/ProductImageIdentity.hpp
    include/output/OutputOwnership.hpp
    include/output/OutputScheduler.hpp
    include/output/MicroTickOutputPacer.hpp
    include/Game/RuntimeState.hpp
    include/Game/SDK.hpp
    include/Game/Structs.hpp
    include/Game/Target.hpp
    include/Game/TargetPipeline.hpp
    include/Game/TargetSolutionTypes.hpp
    include/Game/TriggerBoneSelection.hpp
    include/Game/WeaponCadence.hpp
    include/Game/WeaponSpec.hpp
    include/output/OutputRuntime.hpp
    include/output/TimerResolution.hpp
    include/output/OutputTypes.hpp
    include/output/MockDiagnostics.hpp
    include/Memory/KeyState.hpp
    include/Memory/Memory.h
    include/Memory/MemoryRanges.h
    include/Memory/SimDmaClient.hpp
    include/Renderer/HitboxFillRenderer.hpp
    include/Renderer/IconManager.hpp
    include/Renderer/MonitorSelection.hpp
    include/Renderer/Overlay.hpp
    include/Renderer/Renderer.hpp
    include/Utils/Config.hpp
    include/Utils/CrashDump.hpp
    include/Utils/Diagnostics.hpp
    include/Utils/DisplayWakeLock.hpp
    include/Utils/InputLabels.hpp
    include/Utils/TestServer.hpp
    include/Utils/Types.hpp
    include/Features/UI.hpp
    include/Features/humanizer/AbCurvesAbi.hpp
    include/Features/humanizer/HumanizerConfig.hpp
    include/Features/humanizer/IHumanizerBackend.hpp
    include/Features/humanizer/AbCurvesLoader.hpp
    include/Features/humanizer/RawInputTextureCalibrator.hpp
    include/Features/humanizer/AbCurvesFullBackend.hpp
    include/Features/humanizer/HumanizerRuntime.hpp
    include/Features/aim/BehaviorBoneResolver.hpp
    include/Features/aim/UnifiedAimExecutor.hpp
    include/Features/aim/tactical/TacticalPrng.hpp
    include/Features/aim/tactical/InitiationTakeoverGate.hpp
    include/Features/aim/tactical/EmbreePeekHoldEngine.hpp
    include/Features/aim/tactical/AirborneTacticalPolicy.hpp
    include/Features/aim/tactical/KinematicTailController.hpp
    include/Features/aim/tactical/PureTriggerController.hpp
    include/Features/aim/tactical/RandomizedReactionGate.hpp
    include/Features/aim/tactical/TargetPointMicroOffset.hpp
    include/Features/aim/tactical/SessionTelemetryGuard.hpp
    include/Features/aim/tactical/TacticalPolicyEngine.hpp
    include/Features/ghost/GhostController.hpp
    include/Features/ghost/GhostRuntime.hpp
)

include(cmake/OutputSources.cmake)

# BehaviorPreset built-in factory (single source of truth shared by product and selftests).
add_library(RemakeBehaviorPresets STATIC
    src/config/DefaultBehaviorPresets.cpp
)
target_include_directories(RemakeBehaviorPresets PUBLIC include PRIVATE src vendor/imgui)
if(MSVC)
    target_compile_options(RemakeBehaviorPresets PRIVATE /W3 /wd4244 /wd4267 /wd4305 /wd4200)
endif()

# SimDMA client (opt-in shared-memory transport; shared by UnleashedV3 and selftests referencing Memory).
add_library(SimDmaClientLib STATIC
    src/Memory/SimDmaClient.cpp
)
target_include_directories(SimDmaClientLib PUBLIC
    include
    "${CMAKE_SOURCE_DIR}/../ecs-sim-lab-copy/protocol"
)
if(MSVC)
    target_compile_options(SimDmaClientLib PRIVATE /W3 /wd4244 /wd4267 /wd4305 /wd4200)
endif()

# Capture and pixel processing have no DMA or output-device dependency.
add_library(UnContourVision STATIC
    src/vision/CaptureCard.cpp
    src/vision/ContourDetection.cpp
    src/vision/AsheAmmo.cpp
    src/vision/ZaryaAmmo.cpp
    src/vision/ContourService.cpp
    src/config/ContourSettings.cpp
)
target_include_directories(UnContourVision PUBLIC include PRIVATE src vendor/leechcore vendor/imgui vendor/rapidjson)
target_link_libraries(UnContourVision PUBLIC strmiids ole32 oleaut32 uuid)

set(UNLEASHED_SOURCES
    src/main.cpp
    src/unleashed.rc
    src/Memory/Memory.cpp
    src/Renderer/HitboxFillRenderer.cpp
    src/Renderer/IconManager.cpp
    src/Renderer/Overlay.cpp
    src/Renderer/OverlayWindow.cpp
    src/Renderer/Renderer.cpp
    src/Utils/CrashDump.cpp
    src/Utils/Diagnostics.cpp
    src/Utils/TestServer.cpp
    src/Utils/Types.cpp
    src/Utils/Config.cpp
    src/Features/UI.cpp
    src/ui/WorkspaceShell.cpp
    src/ui/SlotSelector.cpp
    src/ui/Text.cpp
    src/ui/Theme.cpp
    src/config/UiPreferences.cpp
    src/config/HeroSettings.cpp
    src/ui/pages/AimPage.cpp
    src/ui/pages/TriggerPage.cpp
    src/ui/pages/GhostPage.cpp
    src/ui/pages/SkillPages.cpp
    src/ui/pages/AlertPage.cpp
    src/ui/pages/DisplayPages.cpp
    src/ui/pages/SettingsPages.cpp
    src/ui/BehaviorPresetModal.cpp
    src/ui/vision/ContourPanel.cpp
    src/runtime/ProcessSession.cpp
    src/runtime/WorkerGroup.cpp
    src/features/aim/BehaviorController.cpp
    src/features/aim/BehaviorBoneResolver.cpp
    src/features/aim/UnifiedAimExecutor.cpp
    src/features/aim/Smoothing.cpp
    src/features/aim/SessionState.cpp
    src/Features/humanizer/AbCurvesLoader.cpp
    src/Features/humanizer/RawInputTextureCalibrator.cpp
    src/Features/humanizer/AbCurvesFullBackend.cpp
    src/Features/humanizer/HumanizerRuntime.cpp
    src/Features/ghost/GhostRuntime.cpp
    src/features/alerts/Settings.cpp
    src/features/alerts/Speech.cpp
    src/features/alerts/Service.cpp
    src/features/alerts/SkillWorker.cpp
    src/config/HeroProfileWorker.cpp
    src/config/FileTransaction.cpp
    src/config/HeroSlotStore.cpp
    src/features/visuals/EntityVisuals.cpp
    src/features/visuals/HitboxContour.cpp
    src/features/visuals/SceneRenderer.cpp
    src/Game/camera/CameraWorker.cpp
    src/Game/map/MapReader.cpp
    src/Game/entities/EntityDiscovery.cpp
    src/Game/entities/EntityReader.cpp
    src/Game/HeroGeometrySpec.cpp
    src/Game/HeroPerkRuntime.cpp
    src/Game/HeroSkills.cpp
    src/Game/Offsets.cpp
    src/Game/EngineTrace.cpp
    src/Game/EngineTrace/SimTraceBackend.cpp
    src/Game/EmbreeWorldScene.cpp
    src/Game/HybridRayConfluence.cpp
    src/Game/EngineTrace/UnicornBackend.cpp
    src/Game/EngineTrace/VisionProbe.cpp
    src/Game/RayQueryBroker.cpp
    src/Game/RayRuntime.cpp
    src/Game/RayProbeRuntime.cpp
    src/runtime/RayProbeCheck.cpp
    src/Game/V3Raycast.cpp
    src/Features/visuals/RayScene.cpp
    src/Game/WeaponCadence.cpp
    src/Game/WeaponSpec.cpp
    vendor/stb/stb_image.cpp
    ${UNLEASHED_OUTPUT_BACKEND_SOURCES}
    ${UNLEASHED_OUTPUT_ACTION_SOURCES}
    src/output/core/MicroTickOutputPacer.cpp
    src/ui/output/OutputPage.cpp
    src/ui/output/DevicePanels.cpp
    src/ui/output/SerialFields.cpp
    src/ui/output/kmbox_net/Panel.cpp
    src/ui/output/kmbox_serial/Panel.cpp
    src/ui/output/makcu/Panel.cpp
    src/ui/output/ferrum/Panel.cpp
    src/ui/output/catbox/Panel.cpp
    src/ui/output/dhzbox/Panel.cpp
    src/ui/output/mock/Panel.cpp
    src/output/settings/DeviceMaintenance.cpp
    src/output/devices/kmbox_net/Maintenance.cpp
    src/output/platform/NetworkMaintenance.cpp
)

# ============================================================================
# Executable
# ============================================================================

add_executable(UnleashedV3
    ${UNLEASHED_SOURCES}
    ${IMGUI_SOURCES}
)
# The desktop product should not launch a foreground console/Terminal window.
set_target_properties(UnleashedV3 PROPERTIES
    OUTPUT_NAME "UNDMA_V3"
    WIN32_EXECUTABLE TRUE
)
target_link_options(UnleashedV3 PRIVATE /ENTRY:mainCRTStartup)
if(UNLEASHED_OBSERVATION_ONLY)
    target_compile_definitions(UnleashedV3 PRIVATE UNLEASHED_OBSERVATION_ONLY=1)
endif()

# ============================================================================
# Include directories
# ============================================================================

target_include_directories(UnleashedV3 PRIVATE
    src
    include
    vendor/leechcore
    vendor/imgui
    vendor/imgui/backends
    vendor/rapidjson
    vendor/stb
    "${UNICORN_DIR}/include"
    "${EMBREE_DIR}/include"
    "${CMAKE_SOURCE_DIR}/../ecs-sim-lab-copy/protocol"
)

# ============================================================================
# Link libraries
# ============================================================================

target_link_libraries(UnleashedV3 PRIVATE
    comdlg32
    RemakeBehaviorPresets
    SimDmaClientLib
    UnContourVision
    "${CMAKE_SOURCE_DIR}/vendor/leechcore/leechcore.lib"
    "${CMAKE_SOURCE_DIR}/vendor/leechcore/vmm.lib"
    d3d11
    d3dcompiler
    dxgi
    windowscodecs
    ole32
    ws2_32
    winmm
    shell32
    dwmapi
    setupapi
    dbghelp
    # Import library for bin/unicorn.dll. The SDK also ships a 105 MB static unicorn.lib
    # (built against the debug CRT); linking that into the release product produces a
    # 35 MB exe and an MSVCRTD conflict, so the product uses the shared runtime instead.
    "${UNICORN_DIR}/lib/unicorn-import.lib"
    "${EMBREE_DIR}/lib/embree4.lib"
)

# ============================================================================
# Post-build: copy DMA runtime DLLs
# ============================================================================

function(copy_leechcore_runtime target_name)
    # Supplier/SDK components are optional; selecting their source still requires them at runtime.
    foreach(optional_dll FTD2XX.dll vmsavedstatedumpprovider.dll)
        if(EXISTS "${CMAKE_SOURCE_DIR}/vendor/leechcore/${optional_dll}")
            add_custom_command(TARGET ${target_name} POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "${CMAKE_SOURCE_DIR}/vendor/leechcore/${optional_dll}"
                    "$<TARGET_FILE_DIR:${target_name}>")
        endif()
    endforeach()
    add_custom_command(TARGET ${target_name} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${UNICORN_DIR}/bin/unicorn.dll"
            "$<TARGET_FILE_DIR:${target_name}>"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${EMBREE_DIR}/bin/embree4.dll"
            "$<TARGET_FILE_DIR:${target_name}>"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${EMBREE_DIR}/bin/tbb12.dll"
            "$<TARGET_FILE_DIR:${target_name}>"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${EMBREE_DIR}/bin/tbbmalloc.dll"
            "$<TARGET_FILE_DIR:${target_name}>"
        COMMENT "${target_name}: stage unicorn.dll and Embree 4 CPU DLLs next to the product")
    add_custom_command(TARGET ${target_name} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_SOURCE_DIR}/vendor/leechcore/info.db"
            "$<TARGET_FILE_DIR:${target_name}>"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_SOURCE_DIR}/vendor/leechcore/leechcore.dll"
            "$<TARGET_FILE_DIR:${target_name}>"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_SOURCE_DIR}/vendor/leechcore/vmm.dll"
            "$<TARGET_FILE_DIR:${target_name}>"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_SOURCE_DIR}/vendor/leechcore/FTD3XX.dll"
            "$<TARGET_FILE_DIR:${target_name}>"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_SOURCE_DIR}/vendor/leechcore/FTD3XXWU.dll"
            "$<TARGET_FILE_DIR:${target_name}>"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_SOURCE_DIR}/vendor/leechcore/leechcore_device_rawtcp.dll"
            "$<TARGET_FILE_DIR:${target_name}>"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_SOURCE_DIR}/vendor/leechcore/leechcore_device_hvsavedstate.dll"
            "$<TARGET_FILE_DIR:${target_name}>"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_SOURCE_DIR}/vendor/leechcore/leechcore_driver.dll"
            "$<TARGET_FILE_DIR:${target_name}>"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_SOURCE_DIR}/vendor/leechcore/Helper64.dll"
            "$<TARGET_FILE_DIR:${target_name}>"
        COMMAND ${CMAKE_COMMAND} -E make_directory
            "$<TARGET_FILE_DIR:${target_name}>/config_remake"
        COMMAND ${CMAKE_COMMAND}
            "-DSOURCE_CONFIG=${CMAKE_SOURCE_DIR}/config/dma_device.cfg"
            "-DLEGACY_CONFIG=$<TARGET_FILE_DIR:${target_name}>/config/dma_device.cfg"
            "-DOUTPUT_CONFIG=$<TARGET_FILE_DIR:${target_name}>/config_remake/dma_device.cfg"
            -P "${CMAKE_SOURCE_DIR}/cmake/CopyDefaultConfig.cmake"
        COMMAND ${CMAKE_COMMAND} -E copy_directory
            "${CMAKE_SOURCE_DIR}/config/dma-examples"
            "$<TARGET_FILE_DIR:${target_name}>/config_remake/dma-examples"
    )
endfunction()

copy_leechcore_runtime(UnleashedV3)

add_custom_target(V3Assets ALL
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        "${CMAKE_SOURCE_DIR}/assets/icons"
        "$<TARGET_FILE_DIR:UnleashedV3>/assets/icons"
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        "${CMAKE_SOURCE_DIR}/assets/heroes"
        "$<TARGET_FILE_DIR:UnleashedV3>/assets/heroes"
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        "${CMAKE_SOURCE_DIR}/assets/ability-icons"
        "$<TARGET_FILE_DIR:UnleashedV3>/assets/ability-icons"
    DEPENDS UnleashedV3
    COMMENT "Sync V3 runtime icons and UI/overlay portraits, including asset-only changes"
)

# ============================================================================
# Compiler options
# ============================================================================

if(MSVC)
    function(enable_release_symbols target_name)
        target_compile_options(${target_name} PRIVATE "$<$<CONFIG:Release>:/Zi>")
        target_link_options(${target_name} PRIVATE "$<$<CONFIG:Release>:/DEBUG:FULL>")
    endfunction()

    enable_release_symbols(UnleashedV3)
endif()

target_compile_options(UnleashedV3 PRIVATE /W3 /wd4244 /wd4267 /wd4305 /wd4200)
target_compile_definitions(UnleashedV3 PRIVATE _CRT_SECURE_NO_WARNINGS)
if(UNLEASHED_TEST_SERVER)
    target_compile_definitions(UnleashedV3 PRIVATE UNLEASHED_TEST_SERVER=1)
endif()

# ============================================================================
# Optional: V3 offline self-tests (enabled via UNLEASHED_ENABLE_TESTS)
# ============================================================================

if(UNLEASHED_ENABLE_TESTS)
include_directories("${CMAKE_SOURCE_DIR}/../ecs-sim-lab-copy/protocol")
link_libraries(RemakeBehaviorPresets SimDmaClientLib)

# V3 raycast geometry and selector regression. This target is pure local/replay
# work and never opens a game process or an input/output device.
add_executable(V3RaycastSelfTest
    tools/v3_raycast_selftest.cpp
    src/Game/V3Raycast.cpp
    src/Game/EngineTrace.cpp
    src/Game/RayQueryBroker.cpp)
target_include_directories(V3RaycastSelfTest PRIVATE include vendor/imgui)
target_compile_definitions(V3RaycastSelfTest PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)
if(MSVC)
    target_compile_options(V3RaycastSelfTest PRIVATE /W3 /wd4244 /wd4267 /wd4305)
endif()
add_test(NAME V3RaycastSelfTest COMMAND V3RaycastSelfTest)

# V3 Phase 1 target pipeline regression: IntentEngine, Utility scoring,
# AimFirePhase anchoring, AimPriority x HitAcceptance, and legacy config migration.
add_executable(V3TargetPipelineSelfTest
    tools/v3_target_pipeline_selftest.cpp)
target_include_directories(V3TargetPipelineSelfTest PRIVATE include src vendor/leechcore vendor/imgui vendor/rapidjson)
target_compile_definitions(V3TargetPipelineSelfTest PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS _SILENCE_CXX17_ITERATOR_BASE_CLASS_DEPRECATION_WARNING)
if(MSVC)
    target_compile_options(V3TargetPipelineSelfTest PRIVATE /W3 /wd4244 /wd4267 /wd4305 /wd4200)
endif()
add_test(NAME V3TargetPipelineSelfTest COMMAND V3TargetPipelineSelfTest)

# V3 UI preferences persistence & theme color sanitization regression:
# temp-dir Load/Save round-trip, v1/v2/v3 migration, malformed JSON preservation,
# customThemes deduplication/clamping, concurrent visibility mode reads, and luminance cap.
add_executable(V3UiPreferencesSelfTest
    tools/v3_ui_preferences_selftest.cpp
    src/config/UiPreferences.cpp
    src/config/FileTransaction.cpp
    src/ui/Text.cpp)
target_include_directories(V3UiPreferencesSelfTest PRIVATE include src vendor/imgui vendor/rapidjson)
target_compile_definitions(V3UiPreferencesSelfTest PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS _SILENCE_CXX17_ITERATOR_BASE_CLASS_DEPRECATION_WARNING)
if(MSVC)
    target_compile_options(V3UiPreferencesSelfTest PRIVATE /W3 /wd4244 /wd4267 /wd4305 /wd4200)
endif()
add_test(NAME V3UiPreferencesSelfTest COMMAND V3UiPreferencesSelfTest)

# V3 Phase A+ acquisition, DMA admission, PageStore non-blocking cache,
# CaptureRaySetupSeed cancel/drain, and deadline anti-starvation regression.
add_executable(V3AcquisitionPhaseAPlusSelfTest
    tools/v3_acquisition_selftest.cpp
    src/Memory/Memory.cpp
    src/Utils/Diagnostics.cpp)
target_include_directories(V3AcquisitionPhaseAPlusSelfTest PRIVATE include src vendor/leechcore vendor/imgui vendor/rapidjson)
target_compile_definitions(V3AcquisitionPhaseAPlusSelfTest PRIVATE _CRT_SECURE_NO_WARNINGS UNLEASHED_DMA_SESSION_SELFTEST=1)
if(MSVC)
    target_compile_options(V3AcquisitionPhaseAPlusSelfTest PRIVATE /W3 /wd4244 /wd4267 /wd4305 /wd4200)
endif()
target_link_libraries(V3AcquisitionPhaseAPlusSelfTest PRIVATE
    "${CMAKE_SOURCE_DIR}/vendor/leechcore/vmm.lib"
    "${CMAKE_SOURCE_DIR}/vendor/leechcore/leechcore.lib"
    psapi)
add_custom_command(TARGET V3AcquisitionPhaseAPlusSelfTest POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_SOURCE_DIR}/vendor/leechcore/vmm.dll" "$<TARGET_FILE_DIR:V3AcquisitionPhaseAPlusSelfTest>"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_SOURCE_DIR}/vendor/leechcore/leechcore.dll" "$<TARGET_FILE_DIR:V3AcquisitionPhaseAPlusSelfTest>"
    COMMENT "V3AcquisitionPhaseAPlusSelfTest: stage VMM/LeechCore runtime DLLs")
add_test(NAME V3AcquisitionPhaseAPlusSelfTest COMMAND V3AcquisitionPhaseAPlusSelfTest)

# V3 3D depth-stencil hitbox fill regression: zero overlap alpha darkening,
# head occlusion by nearer body capsules, and 1080p multi-hero benchmark.
add_executable(V3HitboxFillSelfTest
    tools/v3_hitbox_fill_selftest.cpp
    src/Renderer/HitboxFillRenderer.cpp)
target_include_directories(V3HitboxFillSelfTest PRIVATE include src vendor/imgui)
target_compile_definitions(V3HitboxFillSelfTest PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)
if(MSVC)
    target_compile_options(V3HitboxFillSelfTest PRIVATE /W3 /wd4244 /wd4267 /wd4305)
endif()
target_link_libraries(V3HitboxFillSelfTest PRIVATE d3d11 d3dcompiler dxgi)
add_test(NAME V3HitboxFillSelfTest COMMAND V3HitboxFillSelfTest)

# V3 Mode 3 (HybridEmbree) regression & local simulation stress benchmark:
# 4-mode visibility contract, static Embree x dynamic collider confluence, OWTR v1 live
# Practice Range 5-ray parity, hitbox multipoint edges, bilateral corner peek-distance
# bisection, and real OW2 map stress simulation.
add_executable(V3EmbreeHybridSelfTest
    tools/v3_embree_hybrid_selftest.cpp
    src/Game/EmbreeWorldScene.cpp
    src/Game/HybridRayConfluence.cpp
    src/Game/RayRuntime.cpp
    src/Game/RayQueryBroker.cpp
    src/Game/EngineTrace.cpp
    src/Game/V3Raycast.cpp
    src/Game/Offsets.cpp
    src/config/UiPreferences.cpp
    src/config/FileTransaction.cpp)
target_include_directories(V3EmbreeHybridSelfTest PRIVATE
    include src vendor/leechcore vendor/imgui vendor/rapidjson "${EMBREE_DIR}/include")
target_compile_definitions(V3EmbreeHybridSelfTest PRIVATE
    NOMINMAX _CRT_SECURE_NO_WARNINGS _SILENCE_CXX17_ITERATOR_BASE_CLASS_DEPRECATION_WARNING)
if(MSVC)
    target_compile_options(V3EmbreeHybridSelfTest PRIVATE /W3 /wd4244 /wd4267 /wd4305 /wd4200)
endif()
target_link_libraries(V3EmbreeHybridSelfTest PRIVATE
    "${EMBREE_DIR}/lib/embree4.lib")
add_custom_command(TARGET V3EmbreeHybridSelfTest POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${EMBREE_DIR}/bin/embree4.dll" "$<TARGET_FILE_DIR:V3EmbreeHybridSelfTest>"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${EMBREE_DIR}/bin/tbb12.dll" "$<TARGET_FILE_DIR:V3EmbreeHybridSelfTest>"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${EMBREE_DIR}/bin/tbbmalloc.dll" "$<TARGET_FILE_DIR:V3EmbreeHybridSelfTest>"
    COMMENT "V3EmbreeHybridSelfTest: stage Embree 4 CPU DLLs")
add_test(NAME V3EmbreeHybridSelfTest COMMAND V3EmbreeHybridSelfTest)

# V3 Mode 3 (HybridEmbree) end-to-end Target.hpp orchestration regression:
# exercises AcquireTargetSolution, AcquireTriggerTarget, multipoint edge targeting,
# PreAim Embree corner bisection + DynamicWorld EdgeFan fallback, off-guidance warmup
# static-skip, and 4-mode non-interference directly through production Target.hpp.
add_executable(V3TargetMode3EndToEndSelfTest
    tools/v3_target_mode3_e2e_selftest.cpp
    src/Game/EmbreeWorldScene.cpp
    src/Game/HybridRayConfluence.cpp
    src/Game/RayRuntime.cpp
    src/Game/RayQueryBroker.cpp
    src/Game/EngineTrace.cpp
    src/Game/V3Raycast.cpp
    src/Game/Offsets.cpp
    src/Game/HeroGeometrySpec.cpp
    src/Game/HeroPerkRuntime.cpp
    src/Game/WeaponSpec.cpp
    src/Utils/Diagnostics.cpp
    src/Utils/Types.cpp
    src/config/UiPreferences.cpp
    src/config/FileTransaction.cpp)
target_include_directories(V3TargetMode3EndToEndSelfTest PRIVATE
    include src vendor/leechcore vendor/imgui vendor/rapidjson "${EMBREE_DIR}/include")
target_compile_definitions(V3TargetMode3EndToEndSelfTest PRIVATE
    NOMINMAX _CRT_SECURE_NO_WARNINGS _SILENCE_CXX17_ITERATOR_BASE_CLASS_DEPRECATION_WARNING)
if(MSVC)
    target_compile_options(V3TargetMode3EndToEndSelfTest PRIVATE /W3 /wd4244 /wd4267 /wd4305 /wd4200 /bigobj)
endif()
target_link_libraries(V3TargetMode3EndToEndSelfTest PRIVATE
    UnContourVision
    "${EMBREE_DIR}/lib/embree4.lib"
    ws2_32 winmm)
add_custom_command(TARGET V3TargetMode3EndToEndSelfTest POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${EMBREE_DIR}/bin/embree4.dll" "$<TARGET_FILE_DIR:V3TargetMode3EndToEndSelfTest>"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${EMBREE_DIR}/bin/tbb12.dll" "$<TARGET_FILE_DIR:V3TargetMode3EndToEndSelfTest>"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${EMBREE_DIR}/bin/tbbmalloc.dll" "$<TARGET_FILE_DIR:V3TargetMode3EndToEndSelfTest>"
    COMMENT "V3TargetMode3EndToEndSelfTest: stage Embree 4 CPU DLLs")
add_test(NAME V3TargetMode3EndToEndSelfTest COMMAND V3TargetMode3EndToEndSelfTest)

# V3 Wave 1 1kHz transport direct path, QPC micro-tick pacer, and lock-free IntentEngine SPSC regression.
add_executable(V3Transport1kHzSelfTest
    tools/v3_transport_1khz_selftest.cpp
    src/output/core/MicroTickOutputPacer.cpp
    src/output/core/OutputOwnership.cpp
    src/output/devices/kmbox_net/Backend.cpp
    src/output/devices/kmbox_serial/Session.cpp
    src/output/devices/makcu/Session.cpp
    src/output/devices/ferrum/Session.cpp
    src/output/protocols/KmTextSession.cpp
    src/output/transport/serial/SerialTransport.cpp
    src/Utils/Diagnostics.cpp)
target_include_directories(V3Transport1kHzSelfTest PRIVATE
    include src vendor/imgui vendor/leechcore)
target_compile_definitions(V3Transport1kHzSelfTest PRIVATE
    NOMINMAX _CRT_SECURE_NO_WARNINGS _SILENCE_CXX17_ITERATOR_BASE_CLASS_DEPRECATION_WARNING)
if(MSVC)
    target_compile_options(V3Transport1kHzSelfTest PRIVATE /W3 /wd4244 /wd4267 /wd4305 /wd4200)
endif()
target_link_libraries(V3Transport1kHzSelfTest PRIVATE ws2_32 winmm setupapi)
add_test(NAME V3Transport1kHzSelfTest COMMAND V3Transport1kHzSelfTest)

# V3 Wave 1 1kHz ABCurves humanizer backend, Raw Input calibrator, and anti-fighting guards regression.
add_executable(V3Humanizer1kHzSelfTest
    tools/v3_humanizer_1khz_selftest.cpp
    src/Features/humanizer/AbCurvesLoader.cpp
    src/Features/humanizer/RawInputTextureCalibrator.cpp
    src/Features/humanizer/AbCurvesFullBackend.cpp
    src/Features/humanizer/HumanizerRuntime.cpp)
target_include_directories(V3Humanizer1kHzSelfTest PRIVATE
    include src vendor/imgui vendor/rapidjson)
target_compile_definitions(V3Humanizer1kHzSelfTest PRIVATE
    NOMINMAX _CRT_SECURE_NO_WARNINGS _SILENCE_CXX17_ITERATOR_BASE_CLASS_DEPRECATION_WARNING)
if(MSVC)
    target_compile_options(V3Humanizer1kHzSelfTest PRIVATE /W3 /wd4244 /wd4267 /wd4305 /wd4200)
endif()
target_link_libraries(V3Humanizer1kHzSelfTest PRIVATE user32)
add_test(NAME V3Humanizer1kHzSelfTest COMMAND V3Humanizer1kHzSelfTest)

# V3 Wave 1 Stage 2 visibility decoupling, exposure ratio fix, InSelectedAimHitWindow static ray block,
# zero-alloc Embree peek probing, and empirical 17.5 m/s^2 + 30 m/s actor gravity regression.
add_executable(V3Stage2RefactorSelfTest
    tools/v3_stage2_refactor_selftest.cpp
    src/Game/EmbreeWorldScene.cpp
    src/Game/HybridRayConfluence.cpp
    src/Game/RayRuntime.cpp
    src/Game/RayQueryBroker.cpp
    src/Game/EngineTrace.cpp
    src/Game/V3Raycast.cpp
    src/Game/Offsets.cpp
    src/Game/HeroGeometrySpec.cpp
    src/Game/HeroPerkRuntime.cpp
    src/Game/WeaponSpec.cpp
    src/Utils/Diagnostics.cpp
    src/Utils/Types.cpp
    src/config/UiPreferences.cpp
    src/config/FileTransaction.cpp)
target_include_directories(V3Stage2RefactorSelfTest PRIVATE
    include src vendor/leechcore vendor/imgui vendor/rapidjson "${EMBREE_DIR}/include")
target_compile_definitions(V3Stage2RefactorSelfTest PRIVATE
    NOMINMAX _CRT_SECURE_NO_WARNINGS _SILENCE_CXX17_ITERATOR_BASE_CLASS_DEPRECATION_WARNING)
if(MSVC)
    target_compile_options(V3Stage2RefactorSelfTest PRIVATE /W3 /wd4244 /wd4267 /wd4305 /wd4200 /bigobj)
endif()
target_link_libraries(V3Stage2RefactorSelfTest PRIVATE
    UnContourVision
    "${EMBREE_DIR}/lib/embree4.lib"
    ws2_32 winmm)
add_custom_command(TARGET V3Stage2RefactorSelfTest POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${EMBREE_DIR}/bin/embree4.dll" "$<TARGET_FILE_DIR:V3Stage2RefactorSelfTest>"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${EMBREE_DIR}/bin/tbb12.dll" "$<TARGET_FILE_DIR:V3Stage2RefactorSelfTest>"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${EMBREE_DIR}/bin/tbbmalloc.dll" "$<TARGET_FILE_DIR:V3Stage2RefactorSelfTest>"
    COMMENT "V3Stage2RefactorSelfTest: stage Embree 4 CPU DLLs")
add_test(NAME V3Stage2RefactorSelfTest COMMAND V3Stage2RefactorSelfTest)

# V3 Wave 2A Embree 6 Tactical Controllers regression (Airborne mixed policy, Shoulder Peek vs Full Swing,
# Post-Kill Inertia, Randomized Reaction Gate + prepared-hold shift, InitiationTakeoverGate, MicroOffset, TelemetryGuard).
add_executable(V3TacticalEmbreeSelfTest
    tools/v3_tactical_embree_selftest.cpp
    src/Game/EmbreeWorldScene.cpp
    src/Utils/Types.cpp)
target_include_directories(V3TacticalEmbreeSelfTest PRIVATE
    include src vendor/leechcore vendor/imgui vendor/rapidjson "${EMBREE_DIR}/include")
target_compile_definitions(V3TacticalEmbreeSelfTest PRIVATE
    NOMINMAX _CRT_SECURE_NO_WARNINGS _SILENCE_CXX17_ITERATOR_BASE_CLASS_DEPRECATION_WARNING)
if(MSVC)
    target_compile_options(V3TacticalEmbreeSelfTest PRIVATE /W3 /wd4244 /wd4267 /wd4305 /wd4200)
endif()
target_link_libraries(V3TacticalEmbreeSelfTest PRIVATE
    "${EMBREE_DIR}/lib/embree4.lib")
add_custom_command(TARGET V3TacticalEmbreeSelfTest POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${EMBREE_DIR}/bin/embree4.dll" "$<TARGET_FILE_DIR:V3TacticalEmbreeSelfTest>"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${EMBREE_DIR}/bin/tbb12.dll" "$<TARGET_FILE_DIR:V3TacticalEmbreeSelfTest>"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${EMBREE_DIR}/bin/tbbmalloc.dll" "$<TARGET_FILE_DIR:V3TacticalEmbreeSelfTest>"
    COMMENT "V3TacticalEmbreeSelfTest: stage Embree 4 CPU DLLs")
add_test(NAME V3TacticalEmbreeSelfTest COMMAND V3TacticalEmbreeSelfTest)

# V3 Batch 1 & Batch 2 refinement regression: non-blocking OutputRuntimeController snapshot,
# single-pass LayoutGuard (0 idTable reads) + zero-DMA geometric sanity checks, ally skip
# standing-height synthesis, and 300 Hz ViewMatrix x configurable entity hot interleave.
add_executable(V3Batch12RefineSelfTest
    tools/v3_batch12_refine_selftest.cpp
    ${UNLEASHED_OUTPUT_BACKEND_SOURCES}
    src/Utils/Diagnostics.cpp
    src/Utils/Types.cpp)
target_include_directories(V3Batch12RefineSelfTest PRIVATE
    include src vendor/leechcore vendor/imgui vendor/rapidjson)
target_compile_definitions(V3Batch12RefineSelfTest PRIVATE
    NOMINMAX _CRT_SECURE_NO_WARNINGS _SILENCE_CXX17_ITERATOR_BASE_CLASS_DEPRECATION_WARNING)
if(MSVC)
    target_compile_options(V3Batch12RefineSelfTest PRIVATE /W3 /wd4244 /wd4267 /wd4305 /wd4200 /bigobj)
endif()
target_link_libraries(V3Batch12RefineSelfTest PRIVATE ws2_32 winmm setupapi bcrypt)
add_test(NAME V3Batch12RefineSelfTest COMMAND V3Batch12RefineSelfTest)

# V3 Batch 3 refinement regression: zero-copy ConsumptionFrame camera-only payload sharing,
# zero-copy SkeletonIdentityWithOverrides parity, Embree 4 SIMD8 rtcIntersect8 TraceBatch
# parity/edge cases, and HitboxContour fast SDF grid + scanline fill-span coalescing.
add_executable(V3Batch3PerfRefineSelfTest
    tools/v3_batch3_perf_refine_selftest.cpp
    src/Game/EmbreeWorldScene.cpp
    src/Utils/Diagnostics.cpp
    src/Utils/Types.cpp)
target_include_directories(V3Batch3PerfRefineSelfTest PRIVATE
    include src vendor/leechcore vendor/imgui vendor/rapidjson "${EMBREE_DIR}/include")
target_compile_definitions(V3Batch3PerfRefineSelfTest PRIVATE
    NOMINMAX _CRT_SECURE_NO_WARNINGS _SILENCE_CXX17_ITERATOR_BASE_CLASS_DEPRECATION_WARNING)
if(MSVC)
    target_compile_options(V3Batch3PerfRefineSelfTest PRIVATE /W3 /wd4244 /wd4267 /wd4305 /wd4200 /bigobj)
endif()
target_link_libraries(V3Batch3PerfRefineSelfTest PRIVATE
    "${EMBREE_DIR}/lib/embree4.lib" ws2_32 winmm)
add_custom_command(TARGET V3Batch3PerfRefineSelfTest POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${EMBREE_DIR}/bin/embree4.dll" "$<TARGET_FILE_DIR:V3Batch3PerfRefineSelfTest>"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${EMBREE_DIR}/bin/tbb12.dll" "$<TARGET_FILE_DIR:V3Batch3PerfRefineSelfTest>"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${EMBREE_DIR}/bin/tbbmalloc.dll" "$<TARGET_FILE_DIR:V3Batch3PerfRefineSelfTest>"
    COMMENT "V3Batch3PerfRefineSelfTest: stage Embree 4 CPU DLLs")
add_test(NAME V3Batch3PerfRefineSelfTest COMMAND V3Batch3PerfRefineSelfTest)

# V3 Batch 4 refinement regression: PreparedEnemyBarriers pre-bake + >24 overflow parity,
# closed-form quadratic + safeguarded Newton-Raphson BallisticSolver, single-pass multi-bone
# NativeHitWindow + trajectory recursion reuse, Vision SSE2 DetectContours + ROI-scoped reuse
# + 40-bit reciprocal NearestMatch + shared DetectHudAmmo, and Embree SIMD parabolic/slot batching.
add_executable(V3Batch4PerfRefineSelfTest
    tools/v3_batch4_perf_refine_selftest.cpp
    src/Game/EmbreeWorldScene.cpp
    src/Game/HybridRayConfluence.cpp
    src/Game/HeroGeometrySpec.cpp
    src/Game/RayQueryBroker.cpp
    src/Game/EngineTrace.cpp
    src/Utils/Diagnostics.cpp
    src/Utils/Types.cpp)
target_include_directories(V3Batch4PerfRefineSelfTest PRIVATE
    include src vendor/leechcore vendor/imgui vendor/rapidjson "${EMBREE_DIR}/include")
target_compile_definitions(V3Batch4PerfRefineSelfTest PRIVATE
    NOMINMAX _CRT_SECURE_NO_WARNINGS _SILENCE_CXX17_ITERATOR_BASE_CLASS_DEPRECATION_WARNING)
if(MSVC)
    target_compile_options(V3Batch4PerfRefineSelfTest PRIVATE /W3 /wd4244 /wd4267 /wd4305 /wd4200 /bigobj)
endif()
target_link_libraries(V3Batch4PerfRefineSelfTest PRIVATE
    UnContourVision
    "${EMBREE_DIR}/lib/embree4.lib" ws2_32 winmm)
add_custom_command(TARGET V3Batch4PerfRefineSelfTest POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${EMBREE_DIR}/bin/embree4.dll" "$<TARGET_FILE_DIR:V3Batch4PerfRefineSelfTest>"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${EMBREE_DIR}/bin/tbb12.dll" "$<TARGET_FILE_DIR:V3Batch4PerfRefineSelfTest>"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${EMBREE_DIR}/bin/tbbmalloc.dll" "$<TARGET_FILE_DIR:V3Batch4PerfRefineSelfTest>"
    COMMENT "V3Batch4PerfRefineSelfTest: stage Embree 4 CPU DLLs")
add_test(NAME V3Batch4PerfRefineSelfTest COMMAND V3Batch4PerfRefineSelfTest)

# V3 Config persistence stall regression: non-blocking async AutoSave/manual SaveAll,
# Config::mutex released during disk I/O + JSON serialization, and lock-free heroSkillPresets reads.
add_executable(V3ConfigPersistenceStallSelfTest
    tools/v3_config_persistence_stall_selftest.cpp
    src/Utils/Config.cpp
    src/Utils/Diagnostics.cpp
    src/Utils/Types.cpp
    src/config/FileTransaction.cpp
    src/config/HeroSettings.cpp
    src/config/HeroSlotStore.cpp
    src/features/alerts/Settings.cpp
    src/Game/HeroPerkRuntime.cpp
    src/Game/WeaponSpec.cpp
    src/Game/WeaponCadence.cpp)
target_include_directories(V3ConfigPersistenceStallSelfTest PRIVATE
    include src vendor/leechcore vendor/imgui vendor/rapidjson)
target_compile_definitions(V3ConfigPersistenceStallSelfTest PRIVATE
    NOMINMAX _CRT_SECURE_NO_WARNINGS _SILENCE_CXX17_ITERATOR_BASE_CLASS_DEPRECATION_WARNING)
if(MSVC)
    target_compile_options(V3ConfigPersistenceStallSelfTest PRIVATE /W3 /wd4244 /wd4267 /wd4305 /wd4200 /bigobj)
endif()
target_link_libraries(V3ConfigPersistenceStallSelfTest PRIVATE UnContourVision winmm)
add_test(NAME V3ConfigPersistenceStallSelfTest COMMAND V3ConfigPersistenceStallSelfTest)

# V3 Read-Only Kinematic Extrapolation & SimulationClock regression:
# interp_context parsing/fail-closed fallback, 300Hz-vs-62.5Hz tick deduplication,
# damped accel, reversal & AD-strafe-spam guard, wall-push suppression, teleport reset,
# empirical 17.5 m/s^2 ballistic gravity, Embree world wall/floor clipping, projectile vs
# hitscan non-overlapping budgets, HitboxMotionAssist deconfliction, INI persistence, and
# 100k hot-path micro-benchmark.
add_executable(V3ExtrapolationSelfTest
    tools/v3_extrapolation_selftest.cpp
    src/Utils/Types.cpp)
target_include_directories(V3ExtrapolationSelfTest PRIVATE
    include src vendor/leechcore vendor/imgui vendor/rapidjson "${EMBREE_DIR}/include")
target_compile_definitions(V3ExtrapolationSelfTest PRIVATE
    NOMINMAX _CRT_SECURE_NO_WARNINGS _SILENCE_CXX17_ITERATOR_BASE_CLASS_DEPRECATION_WARNING)
if(MSVC)
    target_compile_options(V3ExtrapolationSelfTest PRIVATE /W3 /wd4244 /wd4267 /wd4305 /wd4200)
endif()
add_test(NAME V3ExtrapolationSelfTest COMMAND V3ExtrapolationSelfTest)

# V3 P0/P1 regression suite: InCandidateHitWindow SelectedOnly projectileRadius<0 fallback,
# skill-tracking AimPriority & slotTargetRules isolation, Triggerbot override ordering & Aim-slot
# isolation, AimPlan per-hero FOV & boneMask/AimPriority coordination, AimPriority bone ladder
# alignment, profile switch reset of [Humanizer]/[Tactical]/[Extrapolation], and BattleTag
# cold-handoff + Name/nameType trigger.
add_executable(V3P0P1RegressionSelfTest
    tools/v3_p0_p1_regression_selftest.cpp
    src/Utils/Config.cpp
    src/Utils/Diagnostics.cpp
    src/Utils/Types.cpp
    src/config/FileTransaction.cpp
    src/config/HeroSettings.cpp
    src/config/HeroSlotStore.cpp
    src/config/UiPreferences.cpp
    src/features/alerts/Settings.cpp
    src/Game/EmbreeWorldScene.cpp
    src/Game/HybridRayConfluence.cpp
    src/Game/RayRuntime.cpp
    src/Game/RayQueryBroker.cpp
    src/Game/EngineTrace.cpp
    src/Game/V3Raycast.cpp
    src/Game/Offsets.cpp
    src/Game/HeroGeometrySpec.cpp
    src/Game/HeroPerkRuntime.cpp
    src/Game/WeaponSpec.cpp
    src/Game/WeaponCadence.cpp)
target_include_directories(V3P0P1RegressionSelfTest PRIVATE
    include src vendor/leechcore vendor/imgui vendor/rapidjson "${EMBREE_DIR}/include")
target_compile_definitions(V3P0P1RegressionSelfTest PRIVATE
    NOMINMAX _CRT_SECURE_NO_WARNINGS _SILENCE_CXX17_ITERATOR_BASE_CLASS_DEPRECATION_WARNING)
if(MSVC)
    target_compile_options(V3P0P1RegressionSelfTest PRIVATE /W3 /wd4244 /wd4267 /wd4305 /wd4200 /bigobj)
endif()
target_link_libraries(V3P0P1RegressionSelfTest PRIVATE
    UnContourVision
    "${EMBREE_DIR}/lib/embree4.lib"
    ws2_32 winmm)
add_custom_command(TARGET V3P0P1RegressionSelfTest POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${EMBREE_DIR}/bin/embree4.dll" "$<TARGET_FILE_DIR:V3P0P1RegressionSelfTest>"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${EMBREE_DIR}/bin/tbb12.dll" "$<TARGET_FILE_DIR:V3P0P1RegressionSelfTest>"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${EMBREE_DIR}/bin/tbbmalloc.dll" "$<TARGET_FILE_DIR:V3P0P1RegressionSelfTest>"
    COMMENT "V3P0P1RegressionSelfTest: stage Embree 4 CPU DLLs")
add_test(NAME V3P0P1RegressionSelfTest COMMAND V3P0P1RegressionSelfTest)

# V3 Bug History Property-Based & Formal Invariant Verification Suite:
# randomized + adversarial property tests across historical bug-fix commits and
# all formally proved invariants + closed counterexamples.
add_executable(V3BugHistoryPropertySelfTest
    tools/v3_bug_history_property_selftest.cpp
    src/Features/humanizer/AbCurvesLoader.cpp
    src/Features/humanizer/RawInputTextureCalibrator.cpp
    src/Features/humanizer/AbCurvesFullBackend.cpp
    src/output/core/MicroTickOutputPacer.cpp
    src/output/core/OutputOwnership.cpp
    src/Utils/Types.cpp)
target_include_directories(V3BugHistoryPropertySelfTest PRIVATE
    include src vendor/leechcore vendor/imgui vendor/rapidjson "${EMBREE_DIR}/include")
target_compile_definitions(V3BugHistoryPropertySelfTest PRIVATE
    NOMINMAX _CRT_SECURE_NO_WARNINGS _SILENCE_CXX17_ITERATOR_BASE_CLASS_DEPRECATION_WARNING)
if(MSVC)
    target_compile_options(V3BugHistoryPropertySelfTest PRIVATE /W3 /wd4244 /wd4267 /wd4305 /wd4200)
endif()
target_link_libraries(V3BugHistoryPropertySelfTest PRIVATE user32 winmm)
add_test(NAME V3BugHistoryPropertySelfTest COMMAND V3BugHistoryPropertySelfTest)

# Direct property tests for Smoothing.cpp (all 10 methods, C3/C11, CommitAimSmoothingOutput)
# and Config.cpp INI + Hero JSON round-trip equivalence (commits 4542994, 38e32c0, 6555522).
add_executable(V3ConfigSmoothingPropertySelfTest
    tools/v3_config_smoothing_property_selftest.cpp
    src/Features/aim/Smoothing.cpp
    src/Features/aim/UnifiedAimExecutor.cpp
    src/output/core/OutputOwnership.cpp
    src/Utils/Config.cpp
    src/Utils/Diagnostics.cpp
    src/Utils/Types.cpp
    src/config/FileTransaction.cpp
    src/config/HeroSettings.cpp
    src/config/HeroSlotStore.cpp
    src/features/alerts/Settings.cpp
    src/Game/HeroPerkRuntime.cpp
    src/Game/WeaponSpec.cpp
    src/Game/WeaponCadence.cpp)
target_include_directories(V3ConfigSmoothingPropertySelfTest PRIVATE
    include src vendor/leechcore vendor/imgui vendor/rapidjson)
target_compile_definitions(V3ConfigSmoothingPropertySelfTest PRIVATE
    NOMINMAX _CRT_SECURE_NO_WARNINGS _SILENCE_CXX17_ITERATOR_BASE_CLASS_DEPRECATION_WARNING)
if(MSVC)
    target_compile_options(V3ConfigSmoothingPropertySelfTest PRIVATE /W3 /wd4244 /wd4267 /wd4305 /wd4200 /bigobj)
endif()
target_link_libraries(V3ConfigSmoothingPropertySelfTest PRIVATE UnContourVision winmm)
add_test(NAME V3ConfigSmoothingPropertySelfTest COMMAND V3ConfigSmoothingPropertySelfTest)

# System-level invariants & complete historical bug-fix property suite (I11-I18, C18-C32).
add_executable(V3SystemInvariantsPropertySelfTest
    tools/v3_system_invariants_property_selftest.cpp
    src/output/core/OutputScheduler.cpp
    src/output/core/OutputOwnership.cpp
    src/Utils/Diagnostics.cpp
    src/Utils/Types.cpp
    src/Game/EmbreeWorldScene.cpp
    src/Game/HeroPerkRuntime.cpp
    src/Game/WeaponSpec.cpp
    src/Game/WeaponCadence.cpp
    src/Game/HeroGeometrySpec.cpp)
target_include_directories(V3SystemInvariantsPropertySelfTest PRIVATE
    include src vendor/leechcore vendor/imgui vendor/rapidjson "${EMBREE_DIR}/include")
target_compile_definitions(V3SystemInvariantsPropertySelfTest PRIVATE
    NOMINMAX _CRT_SECURE_NO_WARNINGS _SILENCE_CXX17_ITERATOR_BASE_CLASS_DEPRECATION_WARNING)
if(MSVC)
    target_compile_options(V3SystemInvariantsPropertySelfTest PRIVATE /W3 /wd4244 /wd4267 /wd4305 /wd4200 /bigobj)
endif()
target_link_libraries(V3SystemInvariantsPropertySelfTest PRIVATE
    "${EMBREE_DIR}/lib/embree4.lib"
    user32 winmm)
add_test(NAME V3SystemInvariantsPropertySelfTest COMMAND V3SystemInvariantsPropertySelfTest)

# Phase 1 Remake verification gate: BehaviorPreset strong refs, 4 rule kernels vs ABCurves mutual exclusion,
# ED/UN/Pure/AngleThenPixels count models, Q16 convergence quantizer, and config_remake persistence.
add_executable(RemakePresetSchemaSelfTest
    tools/remake_preset_schema_selftest.cpp
    src/Features/aim/Smoothing.cpp
    src/Features/aim/UnifiedAimExecutor.cpp
    src/output/core/OutputOwnership.cpp
    src/Utils/Config.cpp
    src/Utils/Diagnostics.cpp
    src/Utils/Types.cpp
    src/config/FileTransaction.cpp
    src/config/HeroSettings.cpp
    src/config/HeroSlotStore.cpp
    src/features/alerts/Settings.cpp
    src/Game/HeroPerkRuntime.cpp
    src/Game/WeaponSpec.cpp
    src/Game/WeaponCadence.cpp)
target_include_directories(RemakePresetSchemaSelfTest PRIVATE
    include src vendor/leechcore vendor/imgui vendor/rapidjson)
target_compile_definitions(RemakePresetSchemaSelfTest PRIVATE
    NOMINMAX _CRT_SECURE_NO_WARNINGS _SILENCE_CXX17_ITERATOR_BASE_CLASS_DEPRECATION_WARNING)
if(MSVC)
    target_compile_options(RemakePresetSchemaSelfTest PRIVATE /W3 /wd4244 /wd4267 /wd4305 /wd4200 /bigobj)
endif()
target_link_libraries(RemakePresetSchemaSelfTest PRIVATE UnContourVision winmm)
add_test(NAME RemakePresetSchemaSelfTest COMMAND RemakePresetSchemaSelfTest)

# Phase 2 Remake verification gate: BehaviorBoneResolver (ContinuousAnchor / PrecisionCore / TwoStageBone),
# Stage 1 crossover rejection, post-kill human-led switch, targetAcquireGain ramp-in,
# Tracking activation charge gate + live charge projectile speed, and preset tactical overrides.
add_executable(RemakeBoneResolverSwitchSelfTest
    tools/remake_bone_resolver_switch_selftest.cpp
    src/Features/aim/BehaviorBoneResolver.cpp
    src/Game/HeroGeometrySpec.cpp
    src/Game/HeroPerkRuntime.cpp
    src/Game/WeaponSpec.cpp
    src/Utils/Diagnostics.cpp
    src/Utils/Types.cpp)
target_include_directories(RemakeBoneResolverSwitchSelfTest PRIVATE
    include src vendor/leechcore vendor/imgui vendor/rapidjson)
target_compile_definitions(RemakeBoneResolverSwitchSelfTest PRIVATE
    NOMINMAX _CRT_SECURE_NO_WARNINGS _SILENCE_CXX17_ITERATOR_BASE_CLASS_DEPRECATION_WARNING)
if(MSVC)
    target_compile_options(RemakeBoneResolverSwitchSelfTest PRIVATE /W3 /wd4244 /wd4267 /wd4305 /wd4200 /bigobj)
endif()
target_link_libraries(RemakeBoneResolverSwitchSelfTest PRIVATE winmm)
add_test(NAME RemakeBoneResolverSwitchSelfTest COMMAND RemakeBoneResolverSwitchSelfTest)

# Phase 3 Remake verification gate: KinematicTailController (PostKillDropout / TrackingRelease C1
# Hermite + analytic cap / PostFireFollowThrough 4-8ms fence + pre-fire recoil immunity + pitch scale
# + 15-50ms kill seamless upgrade), plus regression locks for Bug #2 (no-target raw residual 1-frame
# yield), Bug #3 (1kHz true dispatched EMA), Bug #4a (1kHz lossless tail), and Bug #4b (SoftFade
# 20-30ms GRU settle + automatic pacer disarm) on both mock backend and real abcurves.dll.
add_executable(RemakeKinematicTailSelfTest
    tools/remake_kinematic_tail_selftest.cpp
    src/Features/humanizer/AbCurvesLoader.cpp
    src/Features/humanizer/RawInputTextureCalibrator.cpp
    src/Features/humanizer/AbCurvesFullBackend.cpp
    src/output/core/MicroTickOutputPacer.cpp
    src/output/core/OutputOwnership.cpp
    src/Utils/Types.cpp)
target_include_directories(RemakeKinematicTailSelfTest PRIVATE
    include src vendor/leechcore vendor/imgui vendor/rapidjson)
target_compile_definitions(RemakeKinematicTailSelfTest PRIVATE
    NOMINMAX _CRT_SECURE_NO_WARNINGS _SILENCE_CXX17_ITERATOR_BASE_CLASS_DEPRECATION_WARNING)
if(MSVC)
    target_compile_options(RemakeKinematicTailSelfTest PRIVATE /W3 /wd4244 /wd4267 /wd4305 /wd4200)
endif()
target_link_libraries(RemakeKinematicTailSelfTest PRIVATE user32 winmm)
add_test(NAME RemakeKinematicTailSelfTest COMMAND RemakeKinematicTailSelfTest)

# Pure Trigger + Peer Ghost verification gate:
# - Pure Trigger: 0 hidden ReactionDelayGate, confirmed-shot early release + 36ms fallback,
#   independent Delay FSM (target-switch cancel + fresh re-verify), IntentEngine Head-Intent Defer,
#   Max Sweep Speed Gate (dt-clamped), Illari charge support, O(1) flying-bone sanity check.
# - Peer Ghost: 3D capsule dual-zone Smoothstep envelope, scalar gain exp smoothing,
#   RawAccel carry conservation + zero/opposite-sign clearing, dt clamp + dual-EMA velocity escape,
#   Sign-Flip Rate == 0, raw==0 => out==0, zero IntentEngine pollution, Hold vs Toggle/Always
#   lock-axis lifecycle + 180ms hysteresis, 1-frame immediate abort, Ferrum/KMBoxNet mock hardware
#   routing + unsupported fail-safe, and legacy postBrake* backward-compatible JSON/INI persistence.
add_executable(RemakeTriggerGhostSelfTest
    tools/remake_trigger_ghost_selftest.cpp
    ${UNLEASHED_OUTPUT_BACKEND_SOURCES}
    src/Utils/Config.cpp
    src/Utils/Diagnostics.cpp
    src/Utils/Types.cpp
    src/config/FileTransaction.cpp
    src/config/HeroSettings.cpp
    src/config/HeroSlotStore.cpp
    src/features/alerts/Settings.cpp
    src/Game/HeroPerkRuntime.cpp
    src/Game/WeaponSpec.cpp
    src/Game/WeaponCadence.cpp)
target_include_directories(RemakeTriggerGhostSelfTest PRIVATE
    include src vendor/leechcore vendor/imgui vendor/rapidjson)
target_compile_definitions(RemakeTriggerGhostSelfTest PRIVATE
    NOMINMAX _CRT_SECURE_NO_WARNINGS _SILENCE_CXX17_ITERATOR_BASE_CLASS_DEPRECATION_WARNING)
if(MSVC)
    target_compile_options(RemakeTriggerGhostSelfTest PRIVATE /W3 /wd4244 /wd4267 /wd4305 /wd4200 /bigobj)
endif()
target_link_libraries(RemakeTriggerGhostSelfTest PRIVATE
    UnContourVision ws2_32 winmm setupapi bcrypt)
add_test(NAME RemakeTriggerGhostSelfTest COMMAND RemakeTriggerGhostSelfTest)

# Phase 5 Remake verification gate: UnifiedAimExecutor instance state isolation (Aim vs Skill vs
# Sequence), live PurePixels & AngleThenPixels screen-projection calibration, parabolic/ballistic
# skill accuracy + Mode 3 Embree over-wall multi-chord (sleep dart, biotic grenade, hook, rock,
# javelin), Ashe fire-pattern cadence + 35ms vertical pause, Genji dash-combo/dragonblade,
# Doomfist RocketPunch horizontal-only lock across 4 kernels x 4 conversion models, and
# MouseMoveOwner::HeroSkill exclusive lease + 25ms trailing soft-mute non-interference.
add_executable(RemakeSkillSequenceAccuracySelfTest
    tools/remake_skill_sequence_accuracy_selftest.cpp
    src/Features/aim/UnifiedAimExecutor.cpp
    src/Game/EmbreeWorldScene.cpp
    src/output/core/MicroTickOutputPacer.cpp
    src/output/core/OutputOwnership.cpp
    src/Utils/Types.cpp)
target_include_directories(RemakeSkillSequenceAccuracySelfTest PRIVATE
    include src vendor/leechcore vendor/imgui vendor/rapidjson "${EMBREE_DIR}/include")
target_compile_definitions(RemakeSkillSequenceAccuracySelfTest PRIVATE
    NOMINMAX _CRT_SECURE_NO_WARNINGS _SILENCE_CXX17_ITERATOR_BASE_CLASS_DEPRECATION_WARNING)
if(MSVC)
    target_compile_options(RemakeSkillSequenceAccuracySelfTest PRIVATE /W3 /wd4244 /wd4267 /wd4305 /wd4200 /bigobj)
endif()
target_link_libraries(RemakeSkillSequenceAccuracySelfTest PRIVATE
    "${EMBREE_DIR}/lib/embree4.lib"
    winmm)
add_custom_command(TARGET RemakeSkillSequenceAccuracySelfTest POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${EMBREE_DIR}/bin/embree4.dll" "$<TARGET_FILE_DIR:RemakeSkillSequenceAccuracySelfTest>"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${EMBREE_DIR}/bin/tbb12.dll" "$<TARGET_FILE_DIR:RemakeSkillSequenceAccuracySelfTest>"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${EMBREE_DIR}/bin/tbbmalloc.dll" "$<TARGET_FILE_DIR:RemakeSkillSequenceAccuracySelfTest>"
    COMMENT "RemakeSkillSequenceAccuracySelfTest: stage Embree 4 CPU DLLs")
add_test(NAME RemakeSkillSequenceAccuracySelfTest COMMAND RemakeSkillSequenceAccuracySelfTest)

# Remake Phase 1-6 Formal Invariants & Audit Counterexamples Property Suite (I19-I26, C38-C55).
add_executable(RemakeInvariantsPropertySelfTest
    tools/remake_invariants_property_selftest.cpp
    src/Features/aim/BehaviorBoneResolver.cpp
    src/Features/aim/UnifiedAimExecutor.cpp
    src/Features/humanizer/AbCurvesLoader.cpp
    src/Features/humanizer/RawInputTextureCalibrator.cpp
    src/Features/humanizer/AbCurvesFullBackend.cpp
    src/Game/HeroGeometrySpec.cpp
    src/Game/HeroPerkRuntime.cpp
    src/Game/WeaponSpec.cpp
    src/output/core/MicroTickOutputPacer.cpp
    src/output/core/OutputOwnership.cpp
    src/output/devices/ferrum/Session.cpp
    src/output/protocols/KmTextSession.cpp
    src/output/transport/serial/SerialTransport.cpp
    src/Utils/Diagnostics.cpp
    src/Utils/Types.cpp)
target_include_directories(RemakeInvariantsPropertySelfTest PRIVATE
    include src vendor/leechcore vendor/imgui vendor/rapidjson)
target_compile_definitions(RemakeInvariantsPropertySelfTest PRIVATE
    NOMINMAX _CRT_SECURE_NO_WARNINGS _SILENCE_CXX17_ITERATOR_BASE_CLASS_DEPRECATION_WARNING)
if(MSVC)
    target_compile_options(RemakeInvariantsPropertySelfTest PRIVATE /W3 /wd4244 /wd4267 /wd4305 /wd4200 /bigobj)
endif()
target_link_libraries(RemakeInvariantsPropertySelfTest PRIVATE
    RemakeBehaviorPresets user32 ws2_32 winmm setupapi)
add_test(NAME RemakeInvariantsPropertySelfTest COMMAND RemakeInvariantsPropertySelfTest)

endif()

# ============================================================================
# Optional: UniCore trace bench (experimental, not part of the product binary)
# ============================================================================

option(UNLEASHED_TRACE_BENCH "Build the UniCore trace bench (requires the Unicorn SDK)" OFF)

if(UNLEASHED_TRACE_BENCH)
    foreach(required
            "${UNICORN_DIR}/include/unicorn/unicorn.h"
            "${UNICORN_DIR}/lib/unicorn-import.lib"
            "${UNICORN_DIR}/bin/unicorn.dll"
            "${CMAKE_SOURCE_DIR}/vendor/leechcore/vmm.lib"
            "${CMAKE_SOURCE_DIR}/vendor/leechcore/leechcore.lib")
        if(NOT EXISTS "${required}")
            message(FATAL_ERROR "UNLEASHED_TRACE_BENCH dependency missing: ${required}")
        endif()
    endforeach()

    add_executable(TraceBench
        tools/trace_bench.cpp
        tools/trace_bench_offline.cpp
        src/Game/EngineTrace.cpp
        src/Game/EngineTrace/UnicornBackend.cpp
        src/Game/EngineTrace/VisionProbe.cpp
    )
    target_include_directories(TraceBench PRIVATE
        include
        vendor/leechcore
        "${UNICORN_DIR}/include")
    target_compile_definitions(TraceBench PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX)
    target_compile_options(TraceBench PRIVATE /W3 /wd4244 /wd4267)
    target_link_libraries(TraceBench PRIVATE
        "${CMAKE_SOURCE_DIR}/vendor/leechcore/vmm.lib"
        "${CMAKE_SOURCE_DIR}/vendor/leechcore/leechcore.lib"
        "${UNICORN_DIR}/lib/unicorn-import.lib"
        psapi.lib)
    add_test(NAME TraceBenchSelfTest COMMAND TraceBench --selftest)

    add_custom_command(TARGET TraceBench POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_SOURCE_DIR}/vendor/leechcore/vmm.dll" "$<TARGET_FILE_DIR:TraceBench>"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_SOURCE_DIR}/vendor/leechcore/leechcore.dll" "$<TARGET_FILE_DIR:TraceBench>"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_SOURCE_DIR}/vendor/leechcore/FTD3XX.dll" "$<TARGET_FILE_DIR:TraceBench>"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_SOURCE_DIR}/vendor/leechcore/FTD3XXWU.dll" "$<TARGET_FILE_DIR:TraceBench>"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_SOURCE_DIR}/vendor/leechcore/Helper64.dll" "$<TARGET_FILE_DIR:TraceBench>"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_SOURCE_DIR}/vendor/leechcore/info.db" "$<TARGET_FILE_DIR:TraceBench>"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${UNICORN_DIR}/bin/unicorn.dll" "$<TARGET_FILE_DIR:TraceBench>"
        COMMENT "TraceBench: stage VMM/LeechCore/Unicorn next to the bench")
endif()

option(UNLEASHED_ENABLE_LEGACY_V3_SCENARIO_TESTS
    "Include legacy 04_SCENARIO/un-dma-v3/tests/cmake/SelfTests.cmake (targets pre-Remake V3 schema)" OFF)

if(UNLEASHED_ENABLE_TESTS)
include_directories("${CMAKE_SOURCE_DIR}/../ecs-sim-lab-copy/protocol")
link_libraries(RemakeBehaviorPresets SimDmaClientLib)
    if(NOT UNLEASHED_TEST_ROOT)
        set(_DEFAULT_TEST_ROOT_CANDIDATES
            "${CMAKE_SOURCE_DIR}/../../04_SCENARIO/un-dma-v3/tests"
            "${CMAKE_SOURCE_DIR}/../../../04_SCENARIO/un-dma-v3/tests")
        foreach(_CANDIDATE_TEST_ROOT IN LISTS _DEFAULT_TEST_ROOT_CANDIDATES)
            if(EXISTS "${_CANDIDATE_TEST_ROOT}/cmake/SelfTests.cmake")
                set(UNLEASHED_TEST_ROOT "${_CANDIDATE_TEST_ROOT}")
                break()
            endif()
        endforeach()
    endif()
    link_libraries(UnContourVision)
    if(UNLEASHED_ENABLE_LEGACY_V3_SCENARIO_TESTS)
        if(NOT UNLEASHED_TEST_ROOT)
            message(FATAL_ERROR "UNLEASHED_TEST_ROOT must point to the V3 self-test root containing cmake/SelfTests.cmake")
        endif()
        include("${UNLEASHED_TEST_ROOT}/cmake/SelfTests.cmake")
        if(EXISTS "${CMAKE_SOURCE_DIR}/cmake/PhaseAPlusTests.cmake")
            include("${CMAKE_SOURCE_DIR}/cmake/PhaseAPlusTests.cmake")
        endif()
    endif()
endif()
