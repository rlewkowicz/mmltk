include(MmltkComponent)

find_package(CURL REQUIRED)
find_package(OpenSSL REQUIRED COMPONENTS Crypto)

mmltk_add_static_component(mmltk::controller::direct_services)
mmltk_register_headers(mmltk_controller_direct_services PUBLIC
        artifact_store.h
        diagnostics/diagnostics_client.h
        file_dialog/file_dialog_catalog.h
        file_dialog/file_dialog_system.h
        settings/settings_system.h
        file_dialog/file_dialog_directory.h
        file_dialog/file_dialog_types.h
        firefox/firefox_process_observation.h
        firefox/firefox_process_owner.h
        persistence_types.h
        progress_observer.h
        diagnostics/runtime_diagnostics.h
        diagnostics/runtime_diagnostic_span.h
        settings/settings_location.h
        settings/settings_store.h
        training/train_command.h
        training/train_process_client.h
        training/run_output.h
        training/train_run_store.h
        vast/vast_client.h
        vast/vast_provider_owner.h)
mmltk_register_headers(mmltk_controller_direct_services PRIVATE
    training/training_identity.h)
mmltk_register_ordinary_sources(
    mmltk_controller_direct_services
    artifact_store.cpp
    diagnostics/diagnostics_client.cpp
    file_dialog/file_dialog_catalog.cpp
    file_dialog/file_dialog_system.cpp
    settings/settings_system.cpp
    settings/settings_setup.cpp
    file_dialog/file_dialog_directory.cpp
    diagnostics/runtime_diagnostics.cpp
    settings/settings_store.cpp
    training/train_command.cpp
    training/train_process_client.cpp
    training/run_output.cpp
    training/train_run_store.cpp
    vast/vast_client.cpp
    vast/vast_provider_owner.cpp
    vast/vast_runtime.cpp)
mmltk_register_module_consumers(mmltk_controller_direct_services
    firefox/firefox_process_owner.cpp)
target_include_directories(mmltk_controller_direct_services PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(mmltk_controller_direct_services
    PUBLIC
        mmltk::common::concurrency
        mmltk::common::system
        mmltk::backend::data
        mmltk::backend::models::rfdetr::contract
        mmltk::common::io
        mmltk::common::types
        mmltk::controller::runtime
        mmltk::controller::application_boundary
        mmltk::controller::contracts
        mmltk::frameworks::gpu
        mmltk::frameworks::process
        mmltk::frameworks::reflection
        mmltk::frameworks::serialization
    PRIVATE
        CURL::libcurl
        OpenSSL::Crypto
        mmltk::common::logging
        nlohmann_json)

mmltk_register_header_isolation(mmltk_controller_direct_services)

## Expose the controller-owned Vast Python bridge path to packaging and launch targets.
set(MMLTK_VAST_BRIDGE_SOURCE
    "${CMAKE_CURRENT_SOURCE_DIR}/vast/vast_bridge.py"
    CACHE INTERNAL "Controller-owned Vast bridge")

mmltk_add_header_component(mmltk_controller_services_test_support
    HEADERS tests/support/settings_test_fixture.h tests/support/diagnostics_test_fixture.h
    LINK mmltk::controller::direct_services mmltk_test_support)

mmltk_target_precompiled_headers(mmltk_controller_direct_services std linux json)

## Register controller service tests with their shared fixtures and backend dependencies.
function(mmltk_add_controller_services_tests)
    set(tests "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests")
    set(mmltk_controller_services_ordinary_test_sources
        ${tests}/application_services.test.cpp
        ${tests}/run_output.test.cpp
        ${tests}/settings.test.cpp
        ${tests}/settings_persistence.test.cpp
        ${tests}/vast_runtime.test.cpp
    )
    if(TARGET mmltk_backend_models_rfdetr_training)
        list(APPEND mmltk_controller_services_ordinary_test_sources
            ${tests}/train_command.test.cpp
            ${tests}/train_run_store.test.cpp)
    endif()
    mmltk_add_catch_suite(mmltk_controller_services_tests "controller::services::")
    mmltk_add_test_child(mmltk_controller_services_tests mmltk_vast_bridge_fixture
        ${tests}/vast_bridge_fixture.cpp)
    target_link_libraries(mmltk_vast_bridge_fixture PRIVATE nlohmann_json)
    mmltk_register_ordinary_sources(
        mmltk_controller_services_tests
        ${mmltk_controller_services_ordinary_test_sources})
    mmltk_register_headers(mmltk_controller_services_tests PRIVATE
        ${tests}/support/diagnostics_client_test_access.h
        ${tests}/support/file_dialog_fixture.h)
    target_link_libraries(mmltk_controller_services_tests PRIVATE
        mmltk_controller_services_test_support
        mmltk_test_support
        mmltk::backend::data
        mmltk::backend::models::rfdetr::contract
        mmltk::common::io
        mmltk::controller::contracts
        mmltk::controller::data_compute_systems
        mmltk::controller::direct_services
        mmltk::frameworks::reflection
        mmltk::frameworks::serialization
        mmltk_backend_data_test_support
        nlohmann_json
    )
    if(TARGET mmltk_backend_models_rfdetr_training)
        target_link_libraries(mmltk_controller_services_tests PRIVATE
            mmltk::backend::models::rfdetr::training)
    endif()
endfunction()

# Called after the desktop factory has registered the physical child fixture.
## Register browser process lifecycle tests separately from the main service suite.
function(mmltk_add_controller_firefox_process_tests)
    mmltk_add_catch_suite(mmltk_controller_firefox_process_tests "controller::firefox-process::")
    mmltk_register_ordinary_sources(mmltk_controller_firefox_process_tests
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/firefox_process_owner.test.cpp)
    target_compile_definitions(mmltk_controller_firefox_process_tests PRIVATE
        "MMLTK_BROWSER_RUNTIME_CHILD_FIXTURE=\"$<TARGET_FILE:mmltk_entrypoints_desktop_child_fixture>\"")
    target_link_libraries(mmltk_controller_firefox_process_tests PRIVATE
        mmltk_test_support mmltk::controller::direct_services nlohmann_json)
    add_dependencies(mmltk_controller_firefox_process_tests mmltk_entrypoints_desktop_child_fixture)
endfunction()
