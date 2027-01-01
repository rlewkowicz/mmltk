## Include the browser runtime build and packaging rules in the configured graph.
option(BUILD_MMLTK_FIREFOX_RUNTIME
    "Build and stage the owned Firefox runtime in the default graph" OFF)
## Persistent build root for the browser toolchain and object directory.
set(MMLTK_FIREFOX_CACHE_ROOT
    "${CMAKE_SOURCE_DIR}/.cache/firefox" CACHE PATH
    "Canonical cache root for owned Firefox build state")
## Distribution directory supplying the files installed with the browser host.
set(MMLTK_FIREFOX_RUNTIME_ROOT
    "${MMLTK_FIREFOX_CACHE_ROOT}/obj-minimal-opt/dist/firefox" CACHE PATH
    "Firefox Linux runtime directory containing the owned executable and libraries")
## Path to the current browser input identity used to decide whether a rebuild is needed.
set(MMLTK_FIREFOX_BUILD_INPUT
    "${MMLTK_FIREFOX_CACHE_ROOT}/build-input.sha256" CACHE FILEPATH
    "Content fingerprint for the owned Firefox source and toolchain")

if(BUILD_MMLTK_FIREFOX_RUNTIME)
    if(NOT CMAKE_BUILD_TYPE STREQUAL "Release")
        message(FATAL_ERROR
            "BUILD_MMLTK_FIREFOX_RUNTIME is supported only by the Release graph.")
    endif()

    set(_mmltk_firefox_source_dir "${CMAKE_SOURCE_DIR}/third_party/firefox")
    set(_mmltk_firefox_mach "${_mmltk_firefox_source_dir}/mach")
    set(_mmltk_traced_command "${MMLTK_NATIVE_TOOLS_EXECUTABLE}")
    set(_mmltk_firefox_build_command
        "${CMAKE_CURRENT_SOURCE_DIR}/build_firefox_runtime.sh")
    if(NOT EXISTS "${_mmltk_firefox_mach}")
        message(FATAL_ERROR "Missing owned Firefox Mach driver: ${_mmltk_firefox_mach}")
    endif()
    if(NOT EXISTS "${_mmltk_traced_command}")
        message(FATAL_ERROR "Missing gated command tracer: ${_mmltk_traced_command}")
    endif()
    if(NOT EXISTS "${_mmltk_firefox_build_command}")
        message(FATAL_ERROR
            "Missing Firefox build command: ${_mmltk_firefox_build_command}")
    endif()
    if(NOT EXISTS "${MMLTK_FIREFOX_BUILD_INPUT}")
        message(FATAL_ERROR
            "Missing Firefox build input fingerprint: ${MMLTK_FIREFOX_BUILD_INPUT}")
    endif()

    set(_mmltk_firefox_runtime_manifest
        "${CMAKE_CURRENT_SOURCE_DIR}/firefox_runtime_files.txt")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
        "${_mmltk_firefox_runtime_manifest}")
    file(STRINGS "${_mmltk_firefox_runtime_manifest}"
        _mmltk_firefox_required_runtime_files)
    set(_mmltk_firefox_runtime_byproducts
        "${MMLTK_FIREFOX_CACHE_ROOT}/obj-minimal-opt/dist/.mmltk-runtime-stage.sha256")
    foreach(_mmltk_firefox_runtime_file IN LISTS
            _mmltk_firefox_required_runtime_files)
        list(APPEND _mmltk_firefox_runtime_byproducts
            "${MMLTK_FIREFOX_RUNTIME_ROOT}/${_mmltk_firefox_runtime_file}")
    endforeach()

    set(_mmltk_firefox_build_stamp
        "${MMLTK_FIREFOX_CACHE_ROOT}/obj-minimal-opt/.mmltk-build-input.sha256")
    add_custom_command(
        OUTPUT "${_mmltk_firefox_build_stamp}"
        COMMAND "${CMAKE_COMMAND}" -E env
            --unset=CC
            --unset=CXX
            --unset=HOST_CC
            --unset=HOST_CXX
            "MMLTK_CPU_TARGET=${MMLTK_CPU_TARGET}"
            "MMLTK_CPU_TUNE=${MMLTK_CPU_TUNE}"
            "MMLTK_FIREFOX_CACHE_ROOT=${MMLTK_FIREFOX_CACHE_ROOT}"
            "SCCACHE_DIR=${MMLTK_FIREFOX_CACHE_ROOT}/sccache"
            "MMLTK_JOBS=${MMLTK_BUILD_JOBS}"
            "MMLTK_FIREFOX_BUILD_INPUT=${MMLTK_FIREFOX_BUILD_INPUT}"
            "MMLTK_WORKSPACE_GRAPHICS_ABI=${MMLTK_WORKSPACE_GRAPHICS_ABI}"
            "MMLTK_FIREFOX_BUILT_INPUT=${_mmltk_firefox_build_stamp}"
            "MMLTK_FIREFOX_MACH=${_mmltk_firefox_mach}"
            "MMLTK_TRACED_COMMAND=${_mmltk_traced_command}"
            bash "${_mmltk_firefox_build_command}"
        DEPENDS
            mmltk_generate_application_bindings
            "${MMLTK_WORKSPACE_GRAPHICS_ABI}"
            "${MMLTK_FIREFOX_BUILD_INPUT}"
            "${_mmltk_firefox_build_command}"
            "${_mmltk_firefox_runtime_manifest}"
        BYPRODUCTS ${_mmltk_firefox_runtime_byproducts}
        WORKING_DIRECTORY "${_mmltk_firefox_source_dir}"
        COMMENT "Building and staging the owned Firefox runtime with ${MMLTK_BUILD_JOBS} workers"
        VERBATIM
    )
    add_custom_target(mmltk_firefox_runtime ALL
        DEPENDS "${_mmltk_firefox_build_stamp}")
endif()
