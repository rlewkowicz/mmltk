include(MmltkComponent)

mmltk_add_static_component(mmltk::backend::ml::layers)
mmltk_register_module_consumers(
    mmltk_backend_ml_layers ms_deform_attn_op.cpp)
mmltk_register_ordinary_sources(mmltk_backend_ml_layers
    ms_deform_attn_autograd.cpp
    ms_deform_attn_cuda_wrapper.cpp
    ms_deform_attn_cuda.cu)
mmltk_register_headers(mmltk_backend_ml_layers PRIVATE
    detail/ms_deform_attn_op_abi.h
    detail/ms_deform_attn_cuda.h
    detail/ms_deform_attn_cuda_launch.h
    detail/ms_deform_im2col_cuda.cuh
)
target_include_directories(mmltk_backend_ml_layers PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
)
target_link_libraries(mmltk_backend_ml_layers
    PRIVATE
        mmltk::common::logging
        CUDA::cudart
)
mmltk_enable_torch(mmltk_backend_ml_layers PUBLIC)
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    # Isolate Torch custom Function instantiations from GCC 16's cross-unit
    # tagged-IValue diagnostic merging, matching RF-DETR's autograd sources.
    set_source_files_properties(ms_deform_attn_autograd.cpp PROPERTIES
        COMPILE_OPTIONS
            "-Wno-stringop-overflow;-Wno-null-dereference;-Wno-array-bounds;-fno-lto"
    )
endif()
mmltk_target_cuda_device_link(mmltk_backend_ml_layers)

## Register the native layer test target against the CUDA and Torch implementations.
function(mmltk_add_backend_ml_layers_tests)
    mmltk_add_catch_suite(mmltk_backend_ml_layers_tests "backend::ml::layers::")
    mmltk_register_module_consumers(
        mmltk_backend_ml_layers_tests
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/ms_deform_attn.test.cpp)
    target_include_directories(mmltk_backend_ml_layers_tests PRIVATE
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/detail)
    target_link_libraries(mmltk_backend_ml_layers_tests PRIVATE
        mmltk_backend_ml_torch_test_support
        mmltk::backend::ml::layers
        CUDA::cudart
    )
    mmltk_enable_torch(mmltk_backend_ml_layers_tests PRIVATE)
    mmltk_enable_native_runtime_rpath(mmltk_backend_ml_layers_tests)
endfunction()

mmltk_register_headers(mmltk_backend_ml_layers PUBLIC ms_deform_attn.h)
