include(MmltkComponent)

mmltk_add_static_component(mmltk::controller::visual_contract)
mmltk_register_headers(mmltk_controller_visual_contract PUBLIC abi/workspace_metadata.h visual/annotation_palette.h visual/visual_system_types.h visual/visual_document.h visual/visual_training_document.h
        visual/visual_source_projection.h visual/visual_source_reader.h)
mmltk_register_ordinary_sources(
    mmltk_controller_visual_contract
    visual/annotation_palette.cpp
    visual/visual_system_types.cpp
    visual/visual_document.cpp)
target_link_libraries(mmltk_controller_visual_contract
    PUBLIC
        mmltk::common::io
        mmltk::backend::media::declarations
        mmltk::backend::imaging::primitives
        mmltk::controller::application_boundary
        mmltk::controller::contracts
        mmltk::frameworks::gpu
        mmltk::frameworks::reflection
        mmltk::frameworks::serialization)
mmltk_link_declarations(mmltk_controller_visual_contract PUBLIC
    mmltk::backend::imaging::resample)
mmltk_register_header_isolation(mmltk_controller_visual_contract)

mmltk_add_static_component(mmltk::controller::visual_runtime)
mmltk_register_headers(mmltk_controller_visual_runtime PUBLIC runtime/visual_runtime.h runtime/visual_runtime_owner.h runtime/visual_diagnostics.h runtime/workspace_input.h)
mmltk_register_ordinary_sources(mmltk_controller_visual_runtime
    runtime/visual_diagnostics.cpp runtime/workspace_input.cpp runtime/visual_runtime_owner.cpp)
mmltk_register_module_consumers(mmltk_controller_visual_runtime runtime/visual_runtime.cpp)
target_link_libraries(mmltk_controller_visual_runtime
    PUBLIC
        mmltk::controller::contracts
        mmltk::controller::visual_contract
        mmltk::frameworks::gpu
        mmltk::frameworks::reflection)
target_link_libraries(mmltk_controller_visual_runtime PRIVATE
    mmltk::backend::imaging::raster
    mmltk::common::types)
mmltk_link_declarations(mmltk_controller_visual_runtime PUBLIC
    mmltk::controller::direct_services)
mmltk_register_header_isolation(mmltk_controller_visual_runtime)

mmltk_add_static_component(mmltk::controller::presentation_system)
mmltk_register_headers(mmltk_controller_presentation_system PUBLIC presentation_system.h presentation_acceptance_gate.h)
mmltk_register_ordinary_sources(
    mmltk_controller_presentation_system presentation_system.cpp presentation_acceptance_gate.cpp)
mmltk_register_module_consumers(
    mmltk_controller_presentation_system
    native_presentation_writer.cpp
    workspace_surface_import_channel.cpp)
mmltk_register_headers(mmltk_controller_presentation_system PRIVATE
    detail/native_presentation_writer_test_access.h
    abi/workspace_frame_signal.h
    abi/workspace_surface_import_abi.h
    detail/workspace_surface_import_channel.h
    workspace_presentation_types.h)
target_link_libraries(mmltk_controller_presentation_system
    PUBLIC
        mmltk::controller::application_boundary
        mmltk::controller::visual_contract
        mmltk::frameworks::gpu
    PRIVATE
        mmltk::controller::visual_runtime
        mmltk::backend::imaging::raster
        mmltk::common::io
        mmltk::common::logging
        CUDA::cuda_driver
        CUDA::cudart)
mmltk_link_declarations(mmltk_controller_presentation_system PUBLIC
    mmltk::controller::visual_runtime)
mmltk_register_header_isolation(mmltk_controller_presentation_system)

add_library(mmltk_controller_presentation_test_support INTERFACE)
mmltk_register_headers(mmltk_controller_presentation_test_support PUBLIC tests/support/workspace_surface_socket_test_utils.hpp detail/native_presentation_writer_test_access.h)
target_link_libraries(mmltk_controller_presentation_test_support INTERFACE mmltk::controller::presentation_system)

mmltk_add_test_support(mmltk_controller_visual_fixture)
mmltk_register_headers(mmltk_controller_visual_fixture PUBLIC tests/support/visual_system_fixture.h tests/support/visual_runtime_fixture.h)
mmltk_register_ordinary_sources(mmltk_controller_visual_fixture tests/support/visual_system_fixture.cpp)
target_link_libraries(mmltk_controller_visual_fixture PUBLIC
    mmltk_frameworks_gpu_test_support
    mmltk_test_support
    mmltk::controller::visual_runtime)

mmltk_add_test_support(mmltk_controller_presentation_writer_fixture)
mmltk_register_headers(mmltk_controller_presentation_writer_fixture PUBLIC tests/support/presentation_writer_fixture.h)
mmltk_register_ordinary_sources(mmltk_controller_presentation_writer_fixture tests/support/presentation_writer_fixture.cpp)
target_link_libraries(mmltk_controller_presentation_writer_fixture
    PUBLIC mmltk_controller_visual_fixture mmltk::controller::presentation_system mmltk::common::fd
    PRIVATE mmltk::common::io)
mmltk_register_header_isolation(mmltk_controller_presentation_writer_fixture)

## Register visual, GPU handoff and acceptance tests with asynchronous CUDA copy interception.
function(mmltk_add_controller_presentation_tests)
    set(tests "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests")
    mmltk_add_catch_suite(mmltk_controller_visual_systems_tests "controller::visual-systems::")
    mmltk_register_ordinary_sources(
        mmltk_controller_visual_systems_tests
        ${tests}/visual_systems.test.cpp
        ${tests}/presentation_contract.test.cpp
        ${tests}/visual_runtime.test.cpp
        ${tests}/native_gallery.test.cpp
        ${tests}/workspace_acceptance_gate.test.cpp
        ${tests}/support/allocation_tracking.cpp)
    mmltk_register_headers(mmltk_controller_visual_systems_tests PRIVATE
        ${tests}/support/acceptance_gate_fixture.h
        ${tests}/support/allocation_tracking.h)
    target_link_libraries(
        mmltk_controller_visual_systems_tests PRIVATE
        mmltk_backend_data_test_support
        mmltk::backend::imaging::raster
        mmltk_backend_media_live_test_support
        mmltk_controller_annotation_test_support
        mmltk_controller_visual_fixture
        mmltk_controller_presentation_writer_fixture
        mmltk_controller_explore_test_support
        mmltk_controller_upscale_test_support
        mmltk_controller_live_test_support
        mmltk_controller_presentation_test_support
        mmltk_test_support
        mmltk::controller::browser::protocol_v17
        mmltk::controller::direct_services
        mmltk::controller::annotation_system
        mmltk::controller::explore_system
        mmltk::controller::live_system
        mmltk::controller::presentation_system
        mmltk::controller::upscale_system
        mmltk::controller::visual_runtime
        mmltk::frameworks::gpu
        mmltk_frameworks_gpu_test_support
        mmltk::backend::ml::runtime
        nlohmann_json)
    target_link_options(mmltk_controller_visual_systems_tests PRIVATE "LINKER:--wrap=cudaMemcpy2DAsync_ptsz")

endfunction()

mmltk_register_header_isolation(mmltk_controller_visual_fixture)
