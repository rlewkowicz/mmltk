include(MmltkComponent)

mmltk_add_static_component(mmltk::controller::annotation_system)
mmltk_register_headers(mmltk_controller_annotation_system PUBLIC
        annotation_system.h)
mmltk_register_ordinary_sources(
    mmltk_controller_annotation_system
    annotation_training_writer.cpp
    annotation_mask.cpp
    annotation_persistence.cpp
    annotation_reducer.cpp
    annotation_system.cpp)
mmltk_register_headers(mmltk_controller_annotation_system PRIVATE
    detail/annotation_training_writer.h
    detail/annotation_mask.h
    detail/annotation_object_identity.h
    detail/annotation_document.h
    detail/annotation_render_state.h)
mmltk_register_module_consumers(
    mmltk_controller_annotation_system
    native_annotation_algorithm.cpp)
target_link_libraries(mmltk_controller_annotation_system
    PUBLIC
        mmltk::controller::application_boundary
        mmltk::controller::contracts
        mmltk::controller::visual_contract
        mmltk::frameworks::gpu
    PRIVATE
        mmltk::backend::data
        mmltk::backend::media::declarations
        mmltk::common::io
        mmltk::frameworks::serialization
        mmltk::controller::visual_runtime
        mmltk::backend::imaging::raster
        mmltk::backend::imaging::primitives
        stb)
mmltk_link_declarations(mmltk_controller_annotation_system PUBLIC
    mmltk::backend::models::rfdetr::contract
    mmltk::controller::visual_runtime)
mmltk_register_header_isolation(mmltk_controller_annotation_system)

add_library(mmltk_controller_annotation_test_support INTERFACE)
mmltk_register_headers(mmltk_controller_annotation_test_support PUBLIC tests/support/annotation_test_utils.hpp)
target_link_libraries(mmltk_controller_annotation_test_support INTERFACE mmltk_test_support mmltk::controller::annotation_system)

## Registers document and workspace tests with Annotation and Explore fixtures.
function(mmltk_add_controller_annotation_tests)
    mmltk_add_catch_suite(mmltk_controller_annotation_tests "controller::annotation::")
    mmltk_register_ordinary_sources(
        mmltk_controller_annotation_tests
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/annotation_document.test.cpp
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/annotation_system.test.cpp)
    target_link_libraries(mmltk_controller_annotation_tests PRIVATE
        mmltk_controller_annotation_test_support
        mmltk_controller_explore_test_support
        mmltk_test_support
        mmltk::controller::annotation_system
        mmltk::controller::visual_runtime)
endfunction()
mmltk_register_headers(mmltk_controller_annotation_test_support PUBLIC tests/support/annotation_system_fixture.h)
target_link_libraries(mmltk_controller_annotation_test_support INTERFACE mmltk_controller_visual_fixture mmltk::controller::annotation_system)

mmltk_register_header_isolation(mmltk_controller_annotation_test_support)
