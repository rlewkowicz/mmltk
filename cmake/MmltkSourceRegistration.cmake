include_guard(GLOBAL)

## Return normalized absolute source paths in the caller's output variable. Resolve
## relative names against the current source directory and preserve their order.
function(_mmltk_absolute_sources output)
    set(paths "")
    foreach(source IN LISTS ARGN)
        if(IS_ABSOLUTE "${source}")
            cmake_path(NORMAL_PATH source)
        else()
            cmake_path(ABSOLUTE_PATH source BASE_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" NORMALIZE)
        endif()
        list(APPEND paths "${source}")
    endforeach()
    set("${output}" "${paths}" PARENT_SCOPE)
endfunction()

## Register one or more headers under the src include root. Choose PUBLIC or PRIVATE. A
## public set on a header-only target becomes an interface requirement.
function(mmltk_register_headers target visibility)
    if(NOT visibility MATCHES "^(PUBLIC|PRIVATE)$" OR NOT ARGN)
        message(FATAL_ERROR "Expected PUBLIC or PRIVATE headers for `${target}`")
    endif()
    _mmltk_absolute_sources(files ${ARGN})

    string(TOLOWER "${visibility}" kind)
    get_target_property(type "${target}" TYPE)
    if(type STREQUAL "INTERFACE_LIBRARY" AND visibility STREQUAL "PUBLIC")
        set(visibility INTERFACE)
    endif()
    target_sources("${target}" "${visibility}"
        FILE_SET "mmltk_${kind}_headers" TYPE HEADERS
        BASE_DIRS "${CMAKE_SOURCE_DIR}/src" FILES ${files})
endfunction()

# A projection consumes declarations with the owner's complete transitive usage
# requirements, without linking or constructing that owner's implementation.
## Apply each declaration owner's compile requirements at the requested visibility.
## CMake evaluates each owner's usage requirements in its own context and omits its
## implementation from the link.
function(mmltk_link_declarations target visibility)
    foreach(_mmltk_owner IN LISTS ARGN)
        # Preserve the dependency's own generator-expression evaluation context.
        # Copying transitive TARGET_PROPERTY lists flattens imported install
        # interfaces (e.g. Torch's relative "include") into this target.
        target_link_libraries("${target}" "${visibility}"
            "$<COMPILE_ONLY:${_mmltk_owner}>")
    endforeach()
endfunction()

## Generate a separate translation unit for each distinct public or private header and
## make the owner depend on the resulting object checks. Register headers first. An
## empty set stops configuration.
function(mmltk_register_header_isolation target)
    get_target_property(_mmltk_public "${target}" HEADER_SET_mmltk_public_headers)
    get_target_property(_mmltk_private "${target}" HEADER_SET_mmltk_private_headers)
    set(_mmltk_headers)
    foreach(_mmltk_set IN ITEMS _mmltk_public _mmltk_private)
        if(${_mmltk_set})
            list(APPEND _mmltk_headers ${${_mmltk_set}})
        endif()
    endforeach()
    if(NOT _mmltk_headers)
        message(FATAL_ERROR "Header isolation requires registered headers for `${target}`")
    endif()
    list(REMOVE_DUPLICATES _mmltk_headers)
    set(_mmltk_sources)
    foreach(_mmltk_header IN LISTS _mmltk_headers)
        file(RELATIVE_PATH _mmltk_relative "${CMAKE_SOURCE_DIR}/src" "${_mmltk_header}")
        set(_mmltk_source
            "${CMAKE_CURRENT_BINARY_DIR}/header-isolation/${target}/src/${_mmltk_relative}.cpp")
        file(GENERATE OUTPUT "${_mmltk_source}"
            CONTENT "#include \"${_mmltk_relative}\"\n")
        list(APPEND _mmltk_sources "${_mmltk_source}")
    endforeach()
    set(_mmltk_check "${target}_header_isolation")
    add_library("${_mmltk_check}" OBJECT EXCLUDE_FROM_ALL)
    mmltk_configure_header_isolation("${_mmltk_check}" "${target}")
    mmltk_register_ordinary_sources("${_mmltk_check}" ${_mmltk_sources})
    add_dependencies("${target}" "${_mmltk_check}")
endfunction()

## Extend an existing header isolation target with both orders of a pair of includes.
## Append the same assertion to each translation unit to catch order-dependent
## declarations.
function(mmltk_register_header_include_orders target first second assertion)
    foreach(_mmltk_order IN ITEMS forward reverse)
        if(_mmltk_order STREQUAL "forward")
            set(_mmltk_content "#include \"${first}\"\n#include \"${second}\"\n")
        else()
            set(_mmltk_content "#include \"${second}\"\n#include \"${first}\"\n")
        endif()
        set(_mmltk_source
            "${CMAKE_CURRENT_BINARY_DIR}/header-isolation/${target}/include-order-${_mmltk_order}.cpp")
        file(GENERATE OUTPUT "${_mmltk_source}" CONTENT "${_mmltk_content}${assertion}\n")
        mmltk_register_ordinary_sources("${target}_header_isolation" "${_mmltk_source}")
    endforeach()
endfunction()

## Add private translation units with module scanning disabled. An empty source list
## leaves the target unchanged.
function(mmltk_register_ordinary_sources target)
    _mmltk_absolute_sources(files ${ARGN})
    if(files)
        set_source_files_properties(${files} PROPERTIES CXX_SCAN_FOR_MODULES OFF)
        target_sources("${target}" PRIVATE ${files})
    endif()
endfunction()

## Register at least one named module provider in a CXX_MODULES file set. Visibility
## defaults to PUBLIC and can be set to PRIVATE before the source list. Providers use
## module scanning and skip precompiled headers.
function(mmltk_register_retained_module_providers target)
    set(_mmltk_visibility PUBLIC)
    set(_mmltk_sources ${ARGN})
    list(LENGTH _mmltk_sources _mmltk_source_count)
    if(_mmltk_source_count GREATER 0 AND
       ("${ARGV1}" STREQUAL "PUBLIC" OR "${ARGV1}" STREQUAL "PRIVATE"))
        list(POP_FRONT _mmltk_sources _mmltk_visibility)
    endif()
    if(NOT _mmltk_sources)
        message(FATAL_ERROR
            "Retained module provider registration requires at least one source")
    endif()

    _mmltk_absolute_sources(_mmltk_modules ${_mmltk_sources})
    set_source_files_properties(${_mmltk_modules} PROPERTIES
        CXX_SCAN_FOR_MODULES ON SKIP_PRECOMPILE_HEADERS ON)
    string(TOLOWER "${_mmltk_visibility}" _mmltk_file_set_visibility)
    target_sources("${target}" "${_mmltk_visibility}"
        FILE_SET "mmltk_${_mmltk_file_set_visibility}_modules"
        TYPE CXX_MODULES
        BASE_DIRS "${CMAKE_SOURCE_DIR}"
        FILES ${_mmltk_modules})
endfunction()

# Implementation units and importers both consume BMIs without providing one.
## Add the target's importers as private sources. Enable dependency scanning and exclude
## them from precompiled headers.
function(mmltk_register_module_consumers target)
    _mmltk_absolute_sources(files ${ARGN})
    if(files)
        set_source_files_properties(${files} PROPERTIES
            CXX_SCAN_FOR_MODULES ON SKIP_PRECOMPILE_HEADERS ON)
        target_sources("${target}" PRIVATE ${files})
    endif()
endfunction()
