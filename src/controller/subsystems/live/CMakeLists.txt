include(MmltkComponent)

mmltk_add_static_component(mmltk::controller::live_system)
mmltk_register_headers(mmltk_controller_live_system PUBLIC
    live_system.h live_algorithm.h analysis/live_model_selection.h live_input.h live_image_metadata.h)
mmltk_register_ordinary_sources(
    mmltk_controller_live_system
    live_algorithm.cpp
    analysis/live_projection.cpp
    live_receiver_copy.cpp)
mmltk_register_module_consumers(mmltk_controller_live_system native_live_algorithm.cpp live_system.cpp)
mmltk_register_headers(mmltk_controller_live_system PRIVATE live_receiver_copy.h analysis/live_analysis_configuration.h analysis/live_projection.h)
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
mmltk_register_headers(mmltk_controller_live_test_support PUBLIC tests/support/live_system_fixture.h)
target_link_libraries(mmltk_controller_live_test_support INTERFACE mmltk_controller_visual_fixture mmltk::controller::live_system)

## Links Live controller tests with capture fixtures and host registration interception.
function(mmltk_add_controller_live_tests)
    mmltk_add_catch_suite(mmltk_controller_live_tests "controller::live::")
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
    mmltk_link_declarations(mmltk_controller_live_tests PRIVATE
        mmltk_controller_services_test_support)
    target_link_options(mmltk_controller_live_tests PRIVATE "LINKER:--wrap=cuMemHostRegister_v2")
endfunction()

mmltk_register_header_isolation(mmltk_controller_live_test_support)
