include(MmltkComponent)

mmltk_add_static_component(mmltk::controller::explore_system)
mmltk_register_headers(mmltk_controller_explore_system PUBLIC explore_system.h explore_algorithm.h explore_render_facts.h explore_acceptance_gate.h)
mmltk_register_ordinary_sources(
    mmltk_controller_explore_system explore_system.cpp explore_acceptance_gate.cpp native_explore_storage.cpp gallery/gallery_thumbnail_cache.cpp gallery/gallery_atlas.cpp)
mmltk_register_headers(mmltk_controller_explore_system PRIVATE native_explore_storage.h gallery/detail/gallery_stream.h gallery/detail/gallery_thumbnail_cache.h gallery/detail/gallery_atlas.h
    gallery/detail/gallery_read_scheduler.h gallery/detail/gallery_descriptor_storage.h gallery/detail/gallery_stream_probe.h
    gallery/detail/gallery_payload.h gallery/detail/gallery_buffer_family.h gallery/detail/gallery_host_allocations.h)
mmltk_register_module_consumers(
    mmltk_controller_explore_system native_explore_algorithm.cpp gallery/gallery_stream.cpp gallery/gallery_read_scheduler.cpp gallery/gallery_descriptor_storage.cpp gallery/gallery_stream_probe.cpp)
target_link_libraries(mmltk_controller_explore_system
    PUBLIC
        mmltk::controller::application_boundary
        mmltk::controller::contracts
        mmltk::controller::visual_contract
        mmltk::frameworks::gpu
    PRIVATE
        mmltk::common::math
        mmltk::frameworks::serialization
        mmltk::controller::visual_runtime
        mmltk::backend::data
        mmltk::backend::imaging::explore
        mmltk::backend::imaging::primitives
        mmltk::controller::runtime
        mmltk::backend::models::rfdetr::augmentation
        mmltk::common::concurrency
        mmltk::common::io
        mmltk::common::system
        mmltk::controller::direct_services)
mmltk_link_declarations(mmltk_controller_explore_system PUBLIC
    mmltk::backend::imaging::explore
    mmltk::backend::models::rfdetr::contract
    mmltk::controller::visual_runtime)
mmltk_register_header_isolation(mmltk_controller_explore_system)

add_library(mmltk_controller_explore_test_support INTERFACE)
mmltk_register_headers(mmltk_controller_explore_test_support PUBLIC tests/support/explore_system_fixture.h)
target_link_libraries(mmltk_controller_explore_test_support INTERFACE
    mmltk_controller_visual_fixture mmltk::controller::explore_system mmltk::controller::direct_services)

## Registers Explore workspace tests against visual fixtures and browser protocol declarations.
function(mmltk_add_controller_explore_tests)
    mmltk_add_catch_suite(mmltk_controller_explore_tests "controller::explore::")
    mmltk_register_ordinary_sources(mmltk_controller_explore_tests
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/explore_system.test.cpp)
    target_link_libraries(mmltk_controller_explore_tests PRIVATE
        mmltk_controller_explore_test_support
        mmltk::controller::browser::protocol_v17)
endfunction()

mmltk_register_header_isolation(mmltk_controller_explore_test_support)
