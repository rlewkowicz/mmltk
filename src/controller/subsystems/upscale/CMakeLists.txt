include(MmltkComponent)

mmltk_add_static_component(mmltk::controller::upscale_system)
mmltk_register_headers(mmltk_controller_upscale_system PUBLIC upscale_system.h)
mmltk_register_module_consumers(
    mmltk_controller_upscale_system upscale_system.cpp)
target_link_libraries(mmltk_controller_upscale_system
    PUBLIC
        mmltk::controller::application_boundary
        mmltk::controller::visual_contract
        mmltk::frameworks::gpu
    PRIVATE
        mmltk::controller::visual_runtime
        mmltk::backend::imaging::raster
        mmltk::backend::imaging::upscale)
mmltk_link_declarations(mmltk_controller_upscale_system PUBLIC
    mmltk::controller::visual_runtime
    mmltk::backend::imaging::upscale)
mmltk_register_header_isolation(mmltk_controller_upscale_system)

add_library(mmltk_controller_upscale_test_support INTERFACE)
mmltk_register_headers(mmltk_controller_upscale_test_support PUBLIC tests/support/upscale_system_fixture.h)
target_link_libraries(mmltk_controller_upscale_test_support INTERFACE mmltk_controller_visual_fixture mmltk::controller::upscale_system )

## Registers controller tests for upscaling requests and visual output ownership.
function(mmltk_add_controller_upscale_tests)
    mmltk_add_catch_suite(mmltk_controller_upscale_tests "controller::upscale::")
    mmltk_register_ordinary_sources(mmltk_controller_upscale_tests
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/upscale_system.test.cpp)
    target_link_libraries(mmltk_controller_upscale_tests PRIVATE
        mmltk_controller_presentation_writer_fixture
        mmltk_controller_upscale_test_support mmltk::backend::ml::runtime mmltk_controller_explore_test_support
        mmltk::vendor::onnxruntime
        mmltk::controller::data_compute_systems)
endfunction()

mmltk_register_header_isolation(mmltk_controller_upscale_test_support)
