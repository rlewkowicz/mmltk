include(MmltkComponent)

mmltk_add_static_component(mmltk::backend::imaging::explore)

mmltk_register_retained_module_providers(mmltk_backend_imaging_explore
    explore_render_core.cppm
    compiled_explore_store.cppm)
mmltk_register_module_consumers(
    mmltk_backend_imaging_explore
    compiled_explore_store.cpp
    explore_render_core.cpp
)
mmltk_register_ordinary_sources(mmltk_backend_imaging_explore
    explore_render_core.cu explore_render_storage.cpp compiled_explore_export.cpp)
mmltk_register_headers(mmltk_backend_imaging_explore PUBLIC
        compiled_explore_export.h detail/explore_render_cuda_abi.h mask_sample.h
        explore_render_storage.h)
mmltk_register_headers(mmltk_backend_imaging_explore PRIVATE
    detail/explore_render_cuda_launch.h)
target_link_libraries(mmltk_backend_imaging_explore
    PUBLIC
        mmltk::backend::data
        mmltk::backend::imaging::primitives
        mmltk::backend::imaging::raster
        mmltk::backend::models::rfdetr::annotation_projection
        CUDA::cudart
    PRIVATE
        mmltk::common::math
        mmltk::backend::imaging::resample
        mmltk::common::concurrency
        mmltk::common::io
        mmltk::frameworks::gpu
)
mmltk_link_declarations(mmltk_backend_imaging_explore PUBLIC
    mmltk::frameworks::reflection)
mmltk_target_cuda_device_link(mmltk_backend_imaging_explore)
mmltk_register_header_isolation(mmltk_backend_imaging_explore)

## Register compiled exploration and rendering tests with their backend dependencies.
function(mmltk_add_backend_imaging_explore_tests)
    set(tests "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests")
    mmltk_add_test_support(mmltk_backend_imaging_explore_test_support)
    mmltk_register_module_consumers(
        mmltk_backend_imaging_explore_test_support
        ${tests}/explore_dataset_fixture.cpp)
    mmltk_register_headers(mmltk_backend_imaging_explore_test_support PUBLIC ${tests}/explore_dataset_fixture.h)
    target_link_libraries(
        mmltk_backend_imaging_explore_test_support PUBLIC
        mmltk_backend_models_rfdetr_augmentation_test_support
        mmltk::backend::data
        mmltk::backend::imaging::resample
        mmltk::backend::imaging::primitives
        mmltk_backend_data_test_support
        PRIVATE
        mmltk::backend::imaging::explore
    )

    mmltk_add_catch_suite(mmltk_backend_imaging_explore_tests "backend::imaging::explore::")
    mmltk_register_module_consumers(
        mmltk_backend_imaging_explore_tests
        ${tests}/explore_priority.test.cpp)
    mmltk_register_ordinary_sources(mmltk_backend_imaging_explore_tests
        ${tests}/explore_export.test.cpp)
    target_link_libraries(mmltk_backend_imaging_explore_tests PRIVATE
        mmltk_backend_imaging_explore_test_support
        mmltk::backend::imaging::primitives
        mmltk_backend_models_rfdetr_augmentation_test_support
        mmltk_test_support
        mmltk::backend::imaging::explore
        mmltk::backend::imaging::raster
        mmltk::controller::explore_system
    )
endfunction()
