include(MmltkComponent)

# Generic reflected boundary declarations do not depend on product-system composition.
mmltk_add_header_component(mmltk::controller::browser::schema
    HEADERS
        schema/stable_identity.h
        schema/system_members.h
        schema/value_schema.h
        schema/application_schema.h
        schema/schema_fingerprint.h
        client_record.h
    LINK mmltk::common::types mmltk::frameworks::reflection mmltk::frameworks::serialization
    DECLARATIONS mmltk::controller::contracts mmltk::controller::visual_contract)

mmltk_add_static_component(mmltk::controller::browser::protocol_v17)
mmltk_register_headers(mmltk_controller_browser_protocol_v17 PUBLIC
        application_materializer.h
        application_event_publisher.h
        visual_control_delivery.h)
mmltk_register_ordinary_sources(
    mmltk_controller_browser_protocol_v17
    client_record.cpp
    visual_control_delivery.cpp)
target_link_libraries(mmltk_controller_browser_protocol_v17
    PUBLIC
        mmltk::common::types
        mmltk::controller::browser::schema
        mmltk::frameworks::reflection
        mmltk::frameworks::serialization
    PRIVATE
        mmltk::controller::application_systems_projection
        Threads::Threads)
mmltk_register_header_isolation(mmltk_controller_browser_protocol_v17)
mmltk_register_header_include_orders(mmltk_controller_browser_protocol_v17
    controller/presentation/visual/visual_system_types.h
    controller/browser/schema/application_schema.h
    [=[#include "controller/application_systems.h"
static_assert(mmltk::controller::browser::ApplicationSchema<mmltk::controller::ApplicationSystems>::BootstrapPayloadBudget() > 0U);]=])

mmltk_add_static_component(mmltk::controller::browser::direct)
mmltk_register_headers(mmltk_controller_browser_direct PUBLIC application_browser_host.h)
mmltk_register_ordinary_sources(
    mmltk_controller_browser_direct application_browser_host.cpp)
target_link_libraries(mmltk_controller_browser_direct
    PUBLIC
        mmltk::controller::browser::protocol_v17
        mmltk::controller::direct_services
        mmltk::frameworks::transport
    PRIVATE
        mmltk::controller::application_systems_projection
        mmltk::controller::application_runtime)
mmltk_register_header_isolation(mmltk_controller_browser_direct)

## Rust destination for the native graphics layouts shared with the workspace.
set(MMLTK_WORKSPACE_GRAPHICS_ABI
    "${CMAKE_BINARY_DIR}/generated/frontend/iced/workspace_graphics_abi.rs"
    CACHE INTERNAL "Canonical generated native graphics layout")
## Generated Rust source containing application protocol types and accessors.
set(MMLTK_APPLICATION_BINDINGS
    "${CMAKE_BINARY_DIR}/generated/frontend/iced/application_bindings.rs"
    CACHE INTERNAL "Canonical generated Rust application bindings")
## Build output identifying the protocol compiled into the native bindings.
set(MMLTK_BROWSER_PROTOCOL_MARKER
    "${CMAKE_BINARY_DIR}/generated/frontend/iced/browser_protocol.marker"
    CACHE INTERNAL "Canonical compiled native browser protocol marker")
## Hexadecimal client records used to compare native and Rust protocol encoding.
set(MMLTK_BROWSER_PROTOCOL_V17_CLIENT_FIXTURE
    "${CMAKE_BINARY_DIR}/generated/frontend/iced/protocol_v17_client_records.hex"
    CACHE INTERNAL "Protocol-17 Rust/native client record fixtures")
## CBOR server records produced for cross-language decoding checks.
set(MMLTK_BROWSER_PROTOCOL_V17_SERVER_FIXTURE
    "${CMAKE_BINARY_DIR}/generated/frontend/iced/protocol_v17_server_records.cbor"
    CACHE INTERNAL "Native protocol-17 server record fixture")

add_executable(mmltk_application_binding_generator EXCLUDE_FROM_ALL)
mmltk_register_ordinary_sources(
    mmltk_application_binding_generator
    application_binding_generator.cpp
    bindings/application_bindings.cpp
    bindings/projections/authoring_emitter.cpp)
target_include_directories(mmltk_application_binding_generator PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/bindings)
mmltk_register_headers(mmltk_application_binding_generator PRIVATE
    bindings/application_bindings.h
    bindings/binding_writer.h
    bindings/value_emitter.h
    bindings/type_emitter.h
    bindings/projections/authoring_emitter.h
    bindings/projections/model_emitter.h
    bindings/projections/catalog_emitter.h
    bindings/projections/settings_emitter.h
    bindings/projections/settings_access_emitter.h
    bindings/outer_routing_emitter.h
    bindings/record_emitter.h
    bindings/projections/visual_emitter.h
    bindings/workspace_abi_emitter.h)
mmltk_configure_component(
    mmltk_application_binding_generator PRIVATE_DECLARATIONS)
mmltk_link_declarations(mmltk_application_binding_generator PRIVATE
    mmltk::controller::browser::schema)
target_link_libraries(
    mmltk_application_binding_generator
    PRIVATE
        mmltk::backend::media::declarations
        mmltk::controller::application_systems_projection
        mmltk::frameworks::serialization)
mmltk_register_header_isolation(mmltk_application_binding_generator)
get_target_property(_schema_headers mmltk_controller_browser_schema
    HEADER_SET_mmltk_public_headers)
get_target_property(_binding_headers mmltk_application_binding_generator
    HEADER_SET_mmltk_private_headers)
add_custom_command(
    OUTPUT
        "${MMLTK_APPLICATION_BINDINGS}"
        "${MMLTK_BROWSER_PROTOCOL_MARKER}"
        "${MMLTK_WORKSPACE_GRAPHICS_ABI}"
    COMMAND "${CMAKE_COMMAND}" -E make_directory
            "${CMAKE_BINARY_DIR}/generated/frontend/iced"
    COMMAND "$<TARGET_FILE:mmltk_application_binding_generator>"
            "${MMLTK_APPLICATION_BINDINGS}"
            "${MMLTK_BROWSER_PROTOCOL_MARKER}"
            "${MMLTK_WORKSPACE_GRAPHICS_ABI}"
    DEPENDS
        mmltk_application_binding_generator
        ${_schema_headers}
        ${_binding_headers}
        ${CMAKE_SOURCE_DIR}/src/controller/presentation/abi/workspace_surface_import_abi.h
        ${CMAKE_SOURCE_DIR}/src/controller/presentation/abi/workspace_frame_signal.h
        ${CMAKE_SOURCE_DIR}/src/controller/presentation/abi/workspace_metadata.h
        ${CMAKE_SOURCE_DIR}/src/controller/presentation/visual/visual_source_reader.h
        ${CMAKE_SOURCE_DIR}/src/controller/presentation/workspace_presentation_types.h
        ${CMAKE_SOURCE_DIR}/src/frameworks/gpu/image/image_geometry.h
        ${CMAKE_SOURCE_DIR}/src/frameworks/gpu/image/image_workspace_access.h
        ${CMAKE_SOURCE_DIR}/src/frameworks/gpu/memory/dma_backing.h
        ${CMAKE_SOURCE_DIR}/src/controller/application_systems.h
    VERBATIM)
add_custom_target(mmltk_generate_application_bindings
    DEPENDS
        "${MMLTK_APPLICATION_BINDINGS}"
        "${MMLTK_BROWSER_PROTOCOL_MARKER}"
        "${MMLTK_WORKSPACE_GRAPHICS_ABI}")

add_executable(mmltk_controller_browser_protocol_v17_fixture EXCLUDE_FROM_ALL)
mmltk_register_ordinary_sources(
    mmltk_controller_browser_protocol_v17_fixture
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/protocol_v17_server_fixture.cpp)
mmltk_configure_component(
    mmltk_controller_browser_protocol_v17_fixture PRIVATE_DECLARATIONS)
mmltk_register_headers(mmltk_controller_browser_protocol_v17_fixture PRIVATE
    tests/annotation_wire_fixture.h)
target_link_libraries(
    mmltk_controller_browser_protocol_v17_fixture
    PRIVATE
        mmltk::backend::models::rfdetr::contract
        mmltk::controller::application_systems_projection
        mmltk::controller::browser::protocol_v17
        mmltk::frameworks::serialization)
# Both fixture generators accept a final output path. Keep unsuccessful writes
# private and let Ninja restat the regular file when its bytes are unchanged.
## Run the fixture producer against a temporary sibling. Replace the output only when its bytes
## change.
function(mmltk_add_protocol_fixture output)
    cmake_parse_arguments(PARSE_ARGV 1 fixture "" "" "PREPARE;COMMAND;DEPENDS")
    if(fixture_PREPARE)
        list(PREPEND fixture_PREPARE COMMAND)
    endif()
    string(CONCAT publish
        [=[out=$1; shift; next="$out.next.$$"; trap 'rm -f -- "$next"' EXIT; ]=]
        [=[rm -f -- "$next"; ]=]
        [=["$@" "$next"; ]=]
        [=[if [[ -f $out && ! -L $out ]]; then ]=]
        [=[if cmp -- "$next" "$out" >/dev/null; then exit 0; else test $? = 1; fi; fi; ]=]
        [=[mv -Tf -- "$next" "$out"]=])
    add_custom_command(
        OUTPUT "${output}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory
                "${CMAKE_BINARY_DIR}/generated/frontend/iced"
        ${fixture_PREPARE}
        COMMAND bash -ec "${publish}" publish-fixture "${output}" ${fixture_COMMAND}
        DEPENDS ${fixture_DEPENDS}
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        VERBATIM)
endfunction()

mmltk_add_protocol_fixture("${MMLTK_BROWSER_PROTOCOL_V17_SERVER_FIXTURE}"
    COMMAND "$<TARGET_FILE:mmltk_controller_browser_protocol_v17_fixture>"
    DEPENDS
        mmltk_controller_browser_protocol_v17_fixture
        "${MMLTK_APPLICATION_BINDINGS}")
add_custom_target(mmltk_controller_browser_protocol_v17_boundary
    DEPENDS
        "${MMLTK_APPLICATION_BINDINGS}"
        "${MMLTK_BROWSER_PROTOCOL_V17_SERVER_FIXTURE}")

add_library(mmltk_controller_browser_test_support INTERFACE)
mmltk_register_headers(mmltk_controller_browser_test_support PUBLIC tests/support/websocket_test_utils.hpp)
target_link_libraries(mmltk_controller_browser_test_support INTERFACE mmltk_cxx26_dialect)

## Register browser boundary tests with their protocol fixtures and binding dependencies.
function(mmltk_add_controller_browser_tests)
    set(tests "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests")
    mmltk_add_catch_suite(mmltk_controller_browser_tests "controller::browser::")
    mmltk_register_ordinary_sources(
        mmltk_controller_browser_tests
        ${tests}/application_browser_contract.test.cpp
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../presentation/tests/support/allocation_tracking.cpp
        ${tests}/application_browser_host.test.cpp
        ${tests}/client_record.test.cpp
    )
    get_target_property(_binding_headers mmltk_application_binding_generator
        HEADER_SET_mmltk_private_headers)
    mmltk_register_headers(mmltk_controller_browser_tests PRIVATE
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../presentation/tests/support/allocation_tracking.h
        ${tests}/annotation_wire_fixture.h
        ${_binding_headers})
    target_include_directories(mmltk_controller_browser_tests PRIVATE
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/bindings)
    target_compile_definitions(mmltk_controller_browser_tests PRIVATE
        MMLTK_PROTOCOL_V17_CLIENT_FIXTURE_PATH="${MMLTK_BROWSER_PROTOCOL_V17_CLIENT_FIXTURE}"
    )
    target_link_libraries(mmltk_controller_browser_tests PRIVATE
        mmltk_frameworks_transport_test_support
        mmltk_controller_browser_test_support
        mmltk_controller_annotation_test_support
        mmltk_controller_presentation_test_support
        mmltk_test_support
        mmltk::controller::application_systems_projection
        mmltk::controller::browser::direct
        mmltk::controller::browser::protocol_v17
        mmltk::controller::presentation_system
        mmltk::frameworks::reflection
        mmltk::frameworks::serialization
    )
    add_dependencies(
        mmltk_controller_browser_tests
        mmltk_controller_browser_protocol_v17_boundary)
    if(TARGET mmltk_frontend_iced_protocol_v17_client_fixture)
        add_dependencies(
            mmltk_controller_browser_tests
            mmltk_frontend_iced_protocol_v17_client_fixture)
    endif()
endfunction()
