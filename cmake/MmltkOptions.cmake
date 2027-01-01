include_guard(GLOBAL)

set(MMLTK_SUPPORTED_BUILD_TYPES Dev Release)
if(CMAKE_CONFIGURATION_TYPES)
    ## Limit multi-configuration generators to Dev and Release so each selectable
    ## configuration has a defined compiler and linker policy.
    set(CMAKE_CONFIGURATION_TYPES
        "${MMLTK_SUPPORTED_BUILD_TYPES}" CACHE STRING
        "Supported mmltk build types" FORCE)
else()
    if(NOT CMAKE_BUILD_TYPE)
        ## Select Dev or Release for a single-configuration graph. An empty selection
        ## defaults to Release. Any other name stops configuration.
        set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
    endif()
    set_property(
        CACHE CMAKE_BUILD_TYPE PROPERTY STRINGS
        ${MMLTK_SUPPORTED_BUILD_TYPES})
    list(FIND MMLTK_SUPPORTED_BUILD_TYPES
        "${CMAKE_BUILD_TYPE}" MMLTK_BUILD_TYPE_INDEX)
    if(MMLTK_BUILD_TYPE_INDEX EQUAL -1)
        string(JOIN ", " MMLTK_SUPPORTED_BUILD_TYPES_TEXT
            ${MMLTK_SUPPORTED_BUILD_TYPES})
        message(FATAL_ERROR
            "mmltk supports only these build types: "
            "${MMLTK_SUPPORTED_BUILD_TYPES_TEXT}")
    endif()
endif()

## Supply a positive worker count per build branch. An empty value uses the host's
## logical core count. Concurrent Release links divide this budget.
set(MMLTK_BUILD_JOBS "" CACHE STRING "Workers available to each build branch")
if(MMLTK_BUILD_JOBS STREQUAL "")
    cmake_host_system_information(RESULT MMLTK_BUILD_JOBS QUERY NUMBER_OF_LOGICAL_CORES)
endif()
if(NOT MMLTK_BUILD_JOBS MATCHES "^[1-9][0-9]*$")
    message(FATAL_ERROR "MMLTK_BUILD_JOBS must be a positive integer, got `${MMLTK_BUILD_JOBS}`.")
endif()

## Enable additional C++ diagnostics such as shadowing, conversions and format checks.
## The shared warning list applies in both Dev and Release.
option(MMLTK_DEV_STRICT_WARNINGS
    "Enable aggressive host-side warnings for the Dev build" ON)

## Make compile and link warnings fatal on configured concrete targets, including NVCC
## compilation and CUDA device linking.
option(MMLTK_WARNINGS_AS_ERRORS
    "Treat compiler warnings as build errors for every project target" ON)

## Instrument Dev host C and C++ code for memory access errors. AddressSanitizer and
## ThreadSanitizer cannot be selected together.
option(MMLTK_DEV_ENABLE_ASAN
    "Enable AddressSanitizer for host-side Dev C++ builds" OFF)

## Detect data races in Dev host C and C++ code. Enabling AddressSanitizer at the same
## time stops configuration.
option(MMLTK_DEV_ENABLE_TSAN
    "Enable ThreadSanitizer for host-side Dev C/C++ builds" OFF)

## Instrument Dev host C and C++ code for undefined behavior. Sanitizer findings
## terminate execution instead of allowing recovery.
option(MMLTK_DEV_ENABLE_UBSAN
    "Enable UndefinedBehaviorSanitizer for host-side Dev C++ builds" OFF)

## Request Clang compilation timing traces. The pinned GNU host toolchain rejects this
## option at configuration time.
option(MMLTK_ENABLE_TIME_TRACE
    "Emit host-side Clang -ftime-trace JSON artifacts during compilation" OFF)

## Allow the Dev analysis graph to use interprocedural optimization when the toolchain
## check succeeds and time tracing is off.
option(MMLTK_STATIC_ANALYSIS_BUILD
    "Configure the repository static-analysis compiler graph" OFF)

## Include the native RF-DETR graph, enabling CUDA and the model, media and workflow
## components that depend on it.
option(BUILD_RFDETR_NATIVE
    "Build native RF-DETR validation backends" ON)

## Enable the Python bridge for upstream RF-DETR checkpoint files. This option defaults
## to BUILD_RFDETR_NATIVE and requires that option to be enabled.
option(BUILD_RFDETR_PYTHON_CHECKPOINT_LOADER
    "Enable embedded Python parsing of upstream RF-DETR .pth checkpoints"
    ${BUILD_RFDETR_NATIVE})
if(BUILD_RFDETR_PYTHON_CHECKPOINT_LOADER AND NOT BUILD_RFDETR_NATIVE)
    message(FATAL_ERROR
        "BUILD_RFDETR_PYTHON_CHECKPOINT_LOADER requires BUILD_RFDETR_NATIVE=ON")
endif()

## Attach private per-language options, warnings and configuration definitions to an
## existing target. Enable profiling only in Dev and record the selected configuration
## in MMLTK_BUILD_CONFIG.
function(mmltk_apply_component_options target)
    if(NOT TARGET "${target}")
        message(FATAL_ERROR "Cannot apply options to unknown target `${target}`")
    endif()

    target_compile_definitions("${target}" PRIVATE
        MMLTK_ENABLE_PROFILING=$<IF:$<CONFIG:Dev>,1,0>
        MMLTK_BUILD_CONFIG=\"$<CONFIG>\"
    )
    foreach(_mmltk_option IN LISTS MMLTK_RELEASE_HOST_COMPILE_OPTIONS)
        target_compile_options("${target}" PRIVATE
            "$<$<AND:$<CONFIG:Release>,$<COMPILE_LANGUAGE:C,CXX>>:${_mmltk_option}>")
    endforeach()
    foreach(_mmltk_option IN LISTS MMLTK_DEV_HOST_COMPILE_OPTIONS)
        target_compile_options("${target}" PRIVATE
            "$<$<AND:$<CONFIG:Dev>,$<COMPILE_LANGUAGE:C,CXX>>:${_mmltk_option}>")
    endforeach()
    foreach(_mmltk_option IN LISTS MMLTK_RELEASE_CUDA_COMPILE_OPTIONS)
        target_compile_options("${target}" PRIVATE
            "$<$<AND:$<CONFIG:Release>,$<COMPILE_LANGUAGE:CUDA>>:${_mmltk_option}>")
    endforeach()
    foreach(_mmltk_option IN LISTS MMLTK_DEV_CUDA_COMPILE_OPTIONS)
        target_compile_options("${target}" PRIVATE
            "$<$<AND:$<CONFIG:Dev>,$<COMPILE_LANGUAGE:CUDA>>:${_mmltk_option}>")
    endforeach()
    foreach(_mmltk_warning IN LISTS MMLTK_PROJECT_CXX_WARNING_FLAGS)
        target_compile_options("${target}" PRIVATE
            $<$<COMPILE_LANGUAGE:CXX>:${_mmltk_warning}>
        )
    endforeach()
    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        target_compile_options("${target}" PRIVATE
            $<$<COMPILE_LANGUAGE:CXX>:-Wframe-larger-than=1048576>
        )
    endif()
    foreach(_mmltk_warning IN LISTS MMLTK_PROJECT_CUDA_WARNING_FLAGS)
        target_compile_options("${target}" PRIVATE
            $<$<COMPILE_LANGUAGE:CUDA>:${_mmltk_warning}>
        )
    endforeach()
endfunction()
