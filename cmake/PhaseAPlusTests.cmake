add_executable(AcquisitionPhaseAPlusSelfTest
    ${CMAKE_SOURCE_DIR}/tests/AcquisitionPhaseAPlusSelfTest.cpp
    ${UNLEASHED_TEST_ROOT}/src/DiscoveryFakeSdk.cpp
    src/Memory/Memory.cpp
    src/Utils/Diagnostics.cpp)
target_compile_definitions(AcquisitionPhaseAPlusSelfTest PRIVATE
    UNLEASHED_DMA_SESSION_SELFTEST
    UNLEASHED_HEALTH_CACHE_TEST
    UNLEASHED_REGISTRY_PRODUCER_TEST
    UNLEASHED_REGISTRY_RELOCATION_TEST
    UNLEASHED_DISCOVERY_TEST
    NOMINMAX
    _CRT_SECURE_NO_WARNINGS)
target_include_directories(AcquisitionPhaseAPlusSelfTest PRIVATE
    ${UNLEASHED_TEST_ROOT}/src
    src
    src/Game/entities
    include
    vendor/imgui
    vendor/leechcore
    vendor/imgui/backends
    vendor/rapidjson
    vendor/stb)
if(MSVC)
    target_compile_options(AcquisitionPhaseAPlusSelfTest PRIVATE /bigobj /W3 /wd4244 /wd4267 /wd4305 /wd4200)
endif()
add_test(NAME AcquisitionPhaseAPlusSelfTest COMMAND AcquisitionPhaseAPlusSelfTest)
set_tests_properties(AcquisitionPhaseAPlusSelfTest PROPERTIES TIMEOUT 60)
