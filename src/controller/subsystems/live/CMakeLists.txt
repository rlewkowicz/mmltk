include(MmltkComponent)

add_library(mmltk_controller_live_system STATIC)
add_library(mmltk::controller::live_system ALIAS
    mmltk_controller_live_system)
mmltk_configure_component(
    mmltk_controller_live_system PUBLIC_DECLARATIONS)
mmltk_register_public_headers(
    mmltk_controller_live_system
    BASE_DIRS ${CMAKE_SOURCE_DIR}
    FILES live_system.h live_model_selection.h)
mmltk_register_ordinary_sources(
    mmltk_controller_live_system
    live_receiver_copy.cpp)
mmltk_register_retained_module_importers(mmltk_controller_live_system native_live_algorithm.cpp live_system.cpp)
mmltk_register_private_headers(
    mmltk_controller_live_system live_receiver_copy.h live_analysis_configuration.h)
target_link_libraries(mmltk_controller_live_system
    PUBLIC
        mmltk::controller::application_boundary
        mmltk::controller::visual_contract
        mmltk::backend::media::live
        mmltk::backend::media::capture
        mmltk::frameworks::gpu
    PRIVATE
        mmltk::backend::data
        mmltk::controller::data_compute_systems
        mmltk::controller::direct_services
        mmltk::backend::models::rfdetr::inference
        mmltk::common::logging
        mmltk::controller::visual_runtime
        mmltk::backend::imaging::raster)
mmltk_link_declarations(mmltk_controller_live_system PUBLIC
    mmltk::controller::visual_runtime
    mmltk::controller::contracts)
mmltk_register_header_isolation(mmltk_controller_live_system)

add_library(mmltk_controller_live_test_support INTERFACE)
mmltk_register_public_headers(mmltk_controller_live_test_support
    BASE_DIRS ${CMAKE_SOURCE_DIR}
    FILES tests/support/live_system_fixture.h)
target_link_libraries(mmltk_controller_live_test_support INTERFACE mmltk_controller_visual_fixture mmltk::controller::live_system)

function(mmltk_add_controller_live_tests)
    add_executable(mmltk_controller_live_tests EXCLUDE_FROM_ALL)
    mmltk_configure_component(mmltk_controller_live_tests PRIVATE_DECLARATIONS)
    mmltk_register_ordinary_sources(mmltk_controller_live_tests
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/live_system.test.cpp)
    target_link_libraries(mmltk_controller_live_tests PRIVATE
        mmltk_controller_live_test_support
        mmltk_frameworks_gpu_hardware_test_support
        mmltk_screen_capture_fixture
        mmltk_backend_media_live_capture_fixture
        mmltk_backend_models_rfdetr_class_artifact_test_support
        mmltk::controller::data_compute_systems
        mmltk_backend_media_live_test_support
        mmltk::backend::media::live
        mmltk_backend_data_test_support)
    target_link_options(mmltk_controller_live_tests PRIVATE "LINKER:--wrap=cuMemHostRegister_v2")
    catch_discover_tests(mmltk_controller_live_tests
        TEST_PREFIX "controller::live::" DISCOVERY_MODE PRE_TEST ADD_TAGS_AS_LABELS)
endfunction()

mmltk_register_header_isolation(mmltk_controller_live_test_support)
