include_guard(GLOBAL)

include("${CMAKE_CURRENT_LIST_DIR}/MmltkOptions.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/MmltkToolchain.cmake")

## Apply Linux target properties and per-language build options exactly once. An unknown
## or previously configured target stops configuration.
function(_mmltk_configure_concrete_target_settings target)
    if(NOT TARGET "${target}")
        message(FATAL_ERROR "Cannot configure unknown concrete target `${target}`")
    endif()
    get_target_property(_mmltk_concrete_configured
        "${target}" MMLTK_CONCRETE_TARGET_CONFIGURED)
    if(_mmltk_concrete_configured)
        message(FATAL_ERROR
            "Concrete target `${target}` was configured more than once")
    endif()
    _mmltk_apply_linux_cxx_target_properties("${target}")
    mmltk_apply_component_options("${target}")
    set_property(TARGET "${target}" PROPERTY
        MMLTK_CONCRETE_TARGET_CONFIGURED ON)
endfunction()

## Configure a first-party target and record its name in the global list used to
## identify project compilation commands, including generated sources.
function(mmltk_configure_concrete_target target)
    _mmltk_configure_concrete_target_settings("${target}")
    set_property(GLOBAL APPEND PROPERTY
        MMLTK_CONFIGURED_CONCRETE_TARGETS "${target}")
endfunction()

## Apply the same concrete build settings to a dependency while keeping it outside the
## first-party target inventory.
function(mmltk_configure_foreign_target target)
    _mmltk_configure_concrete_target_settings("${target}")
endfunction()

## Create a static library with a public C++26 declaration requirement. Register its
## sources on the concrete target formed by replacing each double colon in the alias
## with an underscore.
function(mmltk_add_static_component alias)
    string(REPLACE "::" "_" target "${alias}")
    add_library("${target}" STATIC)
    add_library("${alias}" ALIAS "${target}")
    mmltk_configure_component("${target}" PUBLIC_DECLARATIONS)
endfunction()

## Create a header-only component and compile each header in isolation. HEADERS and LINK
## are required. Optional DECLARATIONS supply compile-only dependencies.
function(mmltk_add_header_component name)
    cmake_parse_arguments(PARSE_ARGV 1 arg "" "" "HEADERS;LINK;DECLARATIONS")
    if(arg_UNPARSED_ARGUMENTS OR arg_KEYWORDS_MISSING_VALUES OR NOT arg_HEADERS OR NOT arg_LINK)
        message(FATAL_ERROR "Expected HEADERS and LINK for ${name}")
    endif()
    string(REPLACE "::" "_" target "${name}")
    add_library("${target}" INTERFACE)
    if(NOT "${name}" STREQUAL "${target}")
        add_library("${name}" ALIAS "${target}")
    endif()
    mmltk_register_headers("${target}" PUBLIC ${arg_HEADERS})
    target_link_libraries("${target}" INTERFACE ${arg_LINK})
    if(arg_DECLARATIONS)
        mmltk_link_declarations("${target}" INTERFACE ${arg_DECLARATIONS})
    endif()
    mmltk_register_header_isolation("${target}")
endfunction()

## Create a static fixture library with public declaration requirements. Build it on
## request or when a dependent target needs it.
function(mmltk_add_test_support target)
    add_library("${target}" STATIC EXCLUDE_FROM_ALL)
    mmltk_configure_component("${target}" PUBLIC_DECLARATIONS)
endfunction()

## Create an executable outside the default build with private C++26 requirements.
## Callers register its sources and dependencies separately.
function(mmltk_add_excluded_executable target)
    add_executable("${target}" EXCLUDE_FROM_ALL)
    mmltk_configure_component("${target}" PRIVATE_DECLARATIONS)
endfunction()

## Create an opt-in Catch executable. CTest discovers cases before testing, prepends the
## supplied prefix to each name and exposes tags as labels.
function(mmltk_add_catch_suite target prefix)
    mmltk_add_excluded_executable("${target}")
    catch_discover_tests("${target}" TEST_PREFIX "${prefix}"
        DISCOVERY_MODE PRE_TEST ADD_TAGS_AS_LABELS)
endfunction()

## Build a one-source helper before its owning test target. The owner receives the
## helper's executable path through a private macro named after the uppercase target.
function(mmltk_add_test_child owner target source)
    add_executable(${target} EXCLUDE_FROM_ALL)
    mmltk_register_ordinary_sources(${target} "${source}")
    mmltk_configure_component(${target} PRIVATE_DECLARATIONS)
    string(TOUPPER "${target}" path_macro)
    target_compile_definitions(${owner} PRIVATE "${path_macro}=\"$<TARGET_FILE:${target}>\"")
    add_dependencies(${owner} ${target})
endfunction()

## Enable embedded Python for this fixture alone. Require the Python interpreter and
## embedding library, and take pybind11 headers from the selected Torch installation.
function(mmltk_link_python_fixture target)
    find_package(Python3 REQUIRED COMPONENTS Interpreter Development.Embed)
    find_path(MMLTK_TEST_PYBIND11_INCLUDE_DIR pybind11/embed.h
        PATHS "${MMLTK_TORCH_ROOT}/include" NO_DEFAULT_PATH REQUIRED)
    target_include_directories(${target} SYSTEM PRIVATE "${MMLTK_TEST_PYBIND11_INCLUDE_DIR}")
    target_link_libraries(${target} PRIVATE Python3::Python)
endfunction()

## Compile isolation checks with the owner's include paths, definitions, options and
## features. Read interface requirements for header-only owners. Disable unity builds,
## precompiled headers and module scanning so each translation unit stands alone.
function(mmltk_configure_header_isolation target owner)
    mmltk_configure_concrete_target("${target}")
    set_target_properties("${target}" PROPERTIES
        UNITY_BUILD OFF DISABLE_PRECOMPILE_HEADERS ON CXX_SCAN_FOR_MODULES OFF)
    # Declaration-only owners expose usage requirements through INTERFACE_*
    # properties; concrete owners expose their effective compilation properties.
    get_target_property(_mmltk_owner_type "${owner}" TYPE)
    set(_mmltk_usage_prefix "")
    if(_mmltk_owner_type STREQUAL "INTERFACE_LIBRARY")
        set(_mmltk_usage_prefix "INTERFACE_")
    endif()
    # Preserve system classifications without linking the check back to its owner.
    target_include_directories("${target}" SYSTEM PRIVATE
        "$<TARGET_PROPERTY:${owner},${_mmltk_usage_prefix}SYSTEM_INCLUDE_DIRECTORIES>")
    set_property(TARGET "${target}" PROPERTY INCLUDE_DIRECTORIES
        "$<TARGET_PROPERTY:${owner},${_mmltk_usage_prefix}INCLUDE_DIRECTORIES>")
    target_compile_definitions("${target}" PRIVATE
        "$<TARGET_PROPERTY:${owner},${_mmltk_usage_prefix}COMPILE_DEFINITIONS>")
    target_compile_options("${target}" PRIVATE
        "$<TARGET_PROPERTY:${owner},${_mmltk_usage_prefix}COMPILE_OPTIONS>")
    target_compile_features("${target}" PRIVATE
        "$<TARGET_PROPERTY:${owner},${_mmltk_usage_prefix}COMPILE_FEATURES>")
endfunction()

## Configure a first-party target and attach the C++26 dialect. Choose exactly one of
## PUBLIC_DECLARATIONS to propagate the requirement or PRIVATE_DECLARATIONS to keep it
## local.
function(mmltk_configure_component target)
    set(options PUBLIC_DECLARATIONS PRIVATE_DECLARATIONS)
    cmake_parse_arguments(MMLTK_COMPONENT
        "${options}" "" "" ${ARGN})
    if(MMLTK_COMPONENT_UNPARSED_ARGUMENTS)
        message(FATAL_ERROR
            "Unknown mmltk_configure_component arguments for `${target}`: "
            "${MMLTK_COMPONENT_UNPARSED_ARGUMENTS}")
    endif()
    if(MMLTK_COMPONENT_PUBLIC_DECLARATIONS
       AND MMLTK_COMPONENT_PRIVATE_DECLARATIONS)
        message(FATAL_ERROR
            "Component `${target}` selected both declaration visibilities")
    endif()
    if(NOT MMLTK_COMPONENT_PUBLIC_DECLARATIONS
       AND NOT MMLTK_COMPONENT_PRIVATE_DECLARATIONS)
        message(FATAL_ERROR
            "Component `${target}` must select PUBLIC_DECLARATIONS or "
            "PRIVATE_DECLARATIONS")
    endif()

    mmltk_configure_concrete_target("${target}")
    if(MMLTK_COMPONENT_PUBLIC_DECLARATIONS)
        set(_mmltk_declaration_visibility PUBLIC)
    else()
        set(_mmltk_declaration_visibility PRIVATE)
    endif()
    target_link_libraries("${target}"
        "${_mmltk_declaration_visibility}" mmltk_cxx26_dialect)
endfunction()

## Copy a nonempty CMAKE_CUDA_ARCHITECTURES list to the target. Leave its existing
## device selection untouched when the list is absent or empty.
function(mmltk_target_cuda_architectures target)
    if(DEFINED CMAKE_CUDA_ARCHITECTURES AND
       NOT CMAKE_CUDA_ARCHITECTURES STREQUAL "")
        set_target_properties("${target}" PROPERTIES
            CUDA_ARCHITECTURES "${CMAKE_CUDA_ARCHITECTURES}")
    endif()
endfunction()

## Compile device code separately for the configured CUDA architectures and resolve
## device symbols when linking this target.
function(mmltk_target_cuda_device_link target)
    set_target_properties("${target}" PROPERTIES
        CUDA_ARCHITECTURES "${CMAKE_CUDA_ARCHITECTURES}"
        CUDA_RESOLVE_DEVICE_SYMBOLS ON
        CUDA_SEPARABLE_COMPILATION ON)
endfunction()

# Call after the owner's sources and compilation settings have been registered.
# Contents may be shared; compiled artifacts deliberately remain target-local.
## Choose one or more of std, linux, torch and json for a private C++ precompiled
## header. Registration must be enabled and unique, with at least two eligible ordinary
## sources. The generated policy lists participants and exclusions, including module
## units and sources with custom compile settings.
function(mmltk_target_precompiled_headers target)
    get_target_property(_mmltk_disabled "${target}" DISABLE_PRECOMPILE_HEADERS)
    get_target_property(_mmltk_existing "${target}" PRECOMPILE_HEADERS)
    if(_mmltk_disabled OR _mmltk_existing OR NOT ARGN)
        message(FATAL_ERROR "Invalid PCH registration for `${target}`")
    endif()
    set(_mmltk_policy "")
    foreach(_mmltk_group IN LISTS ARGN)
        if(NOT _mmltk_group MATCHES "^(std|linux|torch|json)$")
            message(FATAL_ERROR "Unknown PCH group `${_mmltk_group}`")
        endif()
        set(_mmltk_header "${CMAKE_SOURCE_DIR}/src/pch_${_mmltk_group}.h")
        target_precompile_headers("${target}" PRIVATE
            "$<$<COMPILE_LANGUAGE:CXX>:${_mmltk_header}>")
        string(APPEND _mmltk_policy "header\t${_mmltk_header}\n")
    endforeach()
    set_target_properties("${target}" PROPERTIES PCH_WARN_INVALID ON)
    target_compile_options("${target}" PRIVATE
        "$<$<COMPILE_LANGUAGE:CXX>:-Werror=invalid-pch>")

    get_target_property(_mmltk_sources "${target}" SOURCES)
    set(_mmltk_participant_count 0)
    foreach(_mmltk_source IN LISTS _mmltk_sources)
        get_source_file_property(_mmltk_modules "${_mmltk_source}" CXX_SCAN_FOR_MODULES)
        get_source_file_property(_mmltk_skip "${_mmltk_source}" SKIP_PRECOMPILE_HEADERS)
        # A different per-source environment cannot consume the target artifact.
        foreach(_mmltk_property IN ITEMS
                COMPILE_DEFINITIONS COMPILE_OPTIONS COMPILE_FLAGS INCLUDE_DIRECTORIES)
            get_source_file_property(_mmltk_value "${_mmltk_source}" "${_mmltk_property}")
            if(_mmltk_value)
                set(_mmltk_skip ON)
            endif()
        endforeach()
        if(_mmltk_source MATCHES "\\.(cc|cpp|cxx|c\\+\\+|C)$"
           AND NOT _mmltk_modules AND NOT _mmltk_skip)
            math(EXPR _mmltk_participant_count "${_mmltk_participant_count} + 1")
            string(APPEND _mmltk_policy "use\t${_mmltk_source}\n")
        else()
            set_source_files_properties("${_mmltk_source}" PROPERTIES
                SKIP_PRECOMPILE_HEADERS ON)
            string(APPEND _mmltk_policy "skip\t${_mmltk_source}\n")
        endif()
    endforeach()
    if(_mmltk_participant_count LESS 2)
        message(FATAL_ERROR "PCH requires multiple ordinary sources for `${target}`")
    endif()
    # This is generated evidence of the canonical target registration, not a
    # separately maintained source inventory.
    file(GENERATE
        OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/CMakeFiles/${target}.dir/mmltk-pch-policy.txt"
        CONTENT "${_mmltk_policy}")
endfunction()

## Append a build-time library search directory for subsequent runtime path setup.
## Supply INSTALL_DIRECTORY separately when the packaged binary needs that search path.
function(mmltk_register_runtime_library_directory build_directory)
    set(options)
    set(oneValueArgs INSTALL_DIRECTORY)
    cmake_parse_arguments(
        MMLTK_RUNTIME "${options}" "${oneValueArgs}" "" ${ARGN})
    set_property(GLOBAL APPEND PROPERTY
        MMLTK_BUILD_RUNTIME_LIBRARY_DIRECTORIES "${build_directory}")
    if(MMLTK_RUNTIME_INSTALL_DIRECTORY)
        set_property(GLOBAL APPEND PROPERTY
            MMLTK_INSTALL_RUNTIME_LIBRARY_DIRECTORIES
            "${MMLTK_RUNTIME_INSTALL_DIRECTORY}")
    endif()
endfunction()

## Set distinct build and install search paths for an executable, shared library or
## loadable module. Combine GCC and NVIDIA directories with registrations made so far.
## The install path also searches the package library directory relative to the binary.
function(mmltk_enable_native_runtime_rpath target)
    if(NOT TARGET "${target}")
        message(FATAL_ERROR
            "Cannot configure runtime RPATH for unknown target `${target}`")
    endif()
    get_target_property(_mmltk_target_type "${target}" TYPE)
    if(NOT _mmltk_target_type STREQUAL "EXECUTABLE" AND
       NOT _mmltk_target_type STREQUAL "SHARED_LIBRARY" AND
       NOT _mmltk_target_type STREQUAL "MODULE_LIBRARY")
        message(FATAL_ERROR
            "Native runtime RPATH requires a linkable target: `${target}`")
    endif()

    get_property(_mmltk_build_runtime_directories GLOBAL PROPERTY
        MMLTK_BUILD_RUNTIME_LIBRARY_DIRECTORIES)
    set(_mmltk_build_rpath
        "${MMLTK_GCC16_RUNTIME_LIBDIR}"
        ${MMLTK_NVIDIA_LIBRARY_DIRECTORIES}
        ${_mmltk_build_runtime_directories})
    foreach(_mmltk_system_libdir IN ITEMS
            /lib64
            /usr/lib64
            /lib/x86_64-linux-gnu
            /usr/lib/x86_64-linux-gnu)
        if(EXISTS "${_mmltk_system_libdir}")
            list(APPEND _mmltk_build_rpath "${_mmltk_system_libdir}")
        endif()
    endforeach()
    list(REMOVE_DUPLICATES _mmltk_build_rpath)
    set_target_properties("${target}" PROPERTIES
        BUILD_RPATH "${_mmltk_build_rpath}")

    get_property(_mmltk_install_runtime_directories GLOBAL PROPERTY
        MMLTK_INSTALL_RUNTIME_LIBRARY_DIRECTORIES)
    set(_mmltk_install_rpath
        "${MMLTK_GCC16_RUNTIME_LIBDIR}"
        "\$ORIGIN/../${CMAKE_INSTALL_LIBDIR}"
        ${MMLTK_NVIDIA_LIBRARY_DIRECTORIES}
        ${_mmltk_install_runtime_directories})
    list(REMOVE_DUPLICATES _mmltk_install_rpath)
    set_target_properties("${target}" PROPERTIES
        INSTALL_RPATH "${_mmltk_install_rpath}")
endfunction()
