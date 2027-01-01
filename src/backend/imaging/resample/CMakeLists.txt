include(MmltkComponent)
mmltk_add_static_component(mmltk::backend::imaging::resample)
mmltk_register_headers(mmltk_backend_imaging_resample PUBLIC image_resize.h image_resize_cuda.h)
mmltk_register_headers(mmltk_backend_imaging_resample PRIVATE
    detail/torch_resize.h
    detail/perceptual_downscale.h detail/perceptual_downscale_views.h
    detail/perceptual_downscale_math.h detail/perceptual_downscale_completion.h
    detail/perceptual_downscale_accumulation.cuh)
mmltk_register_ordinary_sources(mmltk_backend_imaging_resample
    image_resize.cpp torch_resize.cpp detail/perceptual_downscale.cpp detail/perceptual_downscale_views.cpp)
target_link_libraries(mmltk_backend_imaging_resample
    PUBLIC CUDA::cudart
    PRIVATE mmltk::common::math mmltk::common::types avir mmltk::frameworks::gpu CUDA::cuda_driver)
mmltk_link_declarations(mmltk_backend_imaging_resample PUBLIC
    mmltk::frameworks::reflection)
if(BUILD_RFDETR_NATIVE)
    find_package(OpenMP REQUIRED GLOBAL COMPONENTS CXX)
    target_compile_definitions(mmltk_backend_imaging_resample PRIVATE MMLTK_TORCH_RGB_RESIZE=1)
    target_link_libraries(mmltk_backend_imaging_resample PRIVATE
        mmltk::backend::ml::torch_dependencies OpenMP::OpenMP_CXX)
    mmltk_register_ordinary_sources(mmltk_backend_imaging_resample image_resize_cuda.cu)
    mmltk_target_cuda_device_link(mmltk_backend_imaging_resample)
endif()
add_library(mmltk_backend_imaging_resample_test_support INTERFACE)
mmltk_register_headers(mmltk_backend_imaging_resample_test_support PUBLIC tests/perceptual_downscale_reference.h)
mmltk_link_declarations(mmltk_backend_imaging_resample_test_support INTERFACE
    mmltk::backend::imaging::resample)

## Register the resize suite and include CUDA traversal and Torch checks in native RF-DETR builds.
function(mmltk_add_backend_imaging_resample_tests)
    set(tests "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests")
    mmltk_add_catch_suite(mmltk_backend_imaging_resample_tests "backend::imaging::resample::")
    mmltk_register_headers(mmltk_backend_imaging_resample_tests PRIVATE
        ${tests}/resample_diagnostics.h)
    mmltk_register_ordinary_sources(mmltk_backend_imaging_resample_tests
        ${tests}/image_resize.test.cpp)
    target_link_libraries(mmltk_backend_imaging_resample_tests PRIVATE
        mmltk_backend_imaging_resample_test_support
        mmltk_test_support mmltk::backend::imaging::resample mmltk::frameworks::gpu avir)
    if(BUILD_RFDETR_NATIVE)
        target_compile_definitions(mmltk_backend_imaging_resample_tests PRIVATE MMLTK_TEST_TORCH_RGB_RESIZE=1)
        target_link_libraries(mmltk_backend_imaging_resample_tests PRIVATE
            mmltk::backend::ml::torch_dependencies OpenMP::OpenMP_CXX)
        mmltk_register_ordinary_sources(mmltk_backend_imaging_resample_tests
            ${tests}/image_resize_cuda.test.cpp
            ${tests}/perceptual_downscale_traversal.cu)
        mmltk_register_headers(mmltk_backend_imaging_resample_tests PRIVATE
            ${tests}/perceptual_downscale_traversal.h)
        mmltk_target_cuda_device_link(mmltk_backend_imaging_resample_tests)
        target_link_libraries(mmltk_backend_imaging_resample_tests PRIVATE
            mmltk_frameworks_gpu_hardware_test_support)
    endif()
endfunction()
