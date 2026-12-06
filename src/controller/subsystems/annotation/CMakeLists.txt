include(MmltkComponent)

add_library(mmltk_controller_annotation_system STATIC)
add_library(mmltk::controller::annotation_system ALIAS
    mmltk_controller_annotation_system)
mmltk_configure_component(
    mmltk_controller_annotation_system PUBLIC_DECLARATIONS)
mmltk_register_public_headers(
    mmltk_controller_annotation_system
    BASE_DIRS ${CMAKE_SOURCE_DIR}
    FILES
        annotation_system.h)
mmltk_register_ordinary_sources(
    mmltk_controller_annotation_system
    annotation_training_writer.cpp
    annotation_mask.cpp
    annotation_persistence.cpp
    annotation_reducer.cpp
    annotation_system.cpp)
mmltk_register_private_headers(
    mmltk_controller_annotation_system
    detail/annotation_training_writer.h
    detail/annotation_mask.h
    detail/annotation_object_identity.h
    detail/annotation_document.h
    detail/annotation_render_state.h)
mmltk_register_retained_module_importers(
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
        mmltk::common::io
        mmltk::controller::visual_runtime
        mmltk::backend::imaging::raster
        mmltk::backend::imaging::primitives
        stb)
mmltk_link_declarations(mmltk_controller_annotation_system PUBLIC
    mmltk::controller::visual_runtime)
mmltk_register_header_isolation(mmltk_controller_annotation_system)

add_library(mmltk_controller_annotation_test_support INTERFACE)
mmltk_register_public_headers(mmltk_controller_annotation_test_support
    BASE_DIRS ${CMAKE_SOURCE_DIR}
    FILES tests/support/annotation_test_utils.hpp)
target_link_libraries(mmltk_controller_annotation_test_support INTERFACE mmltk_test_support mmltk::controller::annotation_system)

function(mmltk_add_controller_annotation_tests)
    add_executable(mmltk_controller_annotation_tests EXCLUDE_FROM_ALL)
    mmltk_configure_component(mmltk_controller_annotation_tests PRIVATE_DECLARATIONS)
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
    catch_discover_tests(
        mmltk_controller_annotation_tests
        TEST_PREFIX "controller::annotation::"
        DISCOVERY_MODE PRE_TEST
        ADD_TAGS_AS_LABELS)
endfunction()
mmltk_register_public_headers(mmltk_controller_annotation_test_support
    BASE_DIRS ${CMAKE_SOURCE_DIR}
    FILES tests/support/annotation_system_fixture.h)
target_link_libraries(mmltk_controller_annotation_test_support INTERFACE mmltk_controller_visual_fixture mmltk::controller::annotation_system)

mmltk_register_header_isolation(mmltk_controller_annotation_test_support)
