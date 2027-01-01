include(MmltkComponent)

mmltk_add_header_component(mmltk::backend::models::rfdetr::annotation_projection
    HEADERS
        compiled_annotation.h
        detail/affine_inverse.h
        detail/compiled_annotation_cuda.h
        gpu_augment_types.h
        spatial_erasure.h
    LINK mmltk_cxx26_dialect CUDA::cudart
    DECLARATIONS
        mmltk::backend::data
        mmltk::backend::data::catalog
        mmltk::backend::imaging::primitives
        mmltk::common::math
        mmltk::common::types
        mmltk::frameworks::gpu)

mmltk_add_static_component(mmltk::backend::models::rfdetr::augmentation)

mmltk_register_headers(mmltk_backend_models_rfdetr_augmentation PUBLIC
        annotation_support.h
        sampling.h
        augmentation_plan.h
        gpu_augmentation_donor_index.h
        gpu_augment.h
        gpu_augment_cuda.h)
mmltk_register_retained_module_providers(
    mmltk_backend_models_rfdetr_augmentation
    augmentation_metadata.cppm)
mmltk_register_module_consumers(
    mmltk_backend_models_rfdetr_augmentation
    augmentation_metadata.cpp)
mmltk_register_ordinary_sources(
    mmltk_backend_models_rfdetr_augmentation
    annotation_support.cpp
    augmentation_plan.cpp
    gpu_augment.cpp
    gpu_augment_cuda.cu)
mmltk_register_headers(mmltk_backend_models_rfdetr_augmentation PRIVATE
    detail/gpu_augment_cuda_launch.h
    detail/gpu_augment_plan_math.h)
mmltk_register_header_isolation(mmltk_backend_models_rfdetr_augmentation)
target_include_directories(
    mmltk_backend_models_rfdetr_augmentation PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(
    mmltk_backend_models_rfdetr_augmentation
    PUBLIC
        mmltk::backend::data
        mmltk::backend::imaging::primitives
        mmltk::common::math
        mmltk::backend::models::rfdetr::annotation_projection
        mmltk::backend::models::rfdetr::contract
        CUDA::cudart
        mmltk::frameworks::gpu
    PRIVATE
        mmltk::backend::imaging::resample
        CUDA::cuda_driver)
mmltk_target_cuda_device_link(mmltk_backend_models_rfdetr_augmentation)

mmltk_add_header_component(mmltk_backend_models_rfdetr_augmentation_test_support
    HEADERS tests/gpu_augment_test_support.h tests/copy_paste_fixture.h
    LINK mmltk::backend::models::rfdetr::augmentation)

## Registers the RF-DETR augmentation suite with CUDA and shared resampling fixtures.
function(mmltk_add_backend_models_rfdetr_augmentation_tests)
    mmltk_add_catch_suite(mmltk_backend_models_rfdetr_augmentation_tests "backend::models::rfdetr::augmentation::")
    mmltk_register_module_consumers(
        mmltk_backend_models_rfdetr_augmentation_tests
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/gpu_augment.test.cpp)
    target_link_libraries(
        mmltk_backend_models_rfdetr_augmentation_tests PRIVATE
        mmltk_backend_imaging_resample_test_support
        mmltk_backend_models_rfdetr_augmentation_test_support
        mmltk_test_support
        mmltk::backend::models::rfdetr::augmentation
        CUDA::cudart)
    mmltk_target_cuda_architectures(
        mmltk_backend_models_rfdetr_augmentation_tests)
endfunction()
