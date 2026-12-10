# A rebuild must not reset the device settings beside an existing executable.
# When migrating from legacy config/ to config_remake/, preserve any existing
# customized legacy dma_device.cfg before falling back to the repository template.
if(NOT EXISTS "${OUTPUT_CONFIG}")
    if(DEFINED LEGACY_CONFIG AND NOT "${LEGACY_CONFIG}" STREQUAL "" AND EXISTS "${LEGACY_CONFIG}")
        configure_file("${LEGACY_CONFIG}" "${OUTPUT_CONFIG}" COPYONLY)
    else()
        configure_file("${SOURCE_CONFIG}" "${OUTPUT_CONFIG}" COPYONLY)
    endif()
endif()
