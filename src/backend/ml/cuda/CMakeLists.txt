include(MmltkComponent)

mmltk_add_static_component(mmltk::backend::ml::cuda)

mmltk_register_headers(mmltk_backend_ml_cuda PUBLIC
        torch_autocast_scope.h
        numa_host_tensor.h
        tensor_readback.h
        torch_cuda_utils.h
        shared_cuda_event.h)

mmltk_register_retained_module_providers(
    mmltk_backend_ml_cuda torch_cuda_scope.cppm)
mmltk_register_module_consumers(mmltk_backend_ml_cuda
    detail/torch_cuda_scope.cpp
)
mmltk_register_ordinary_sources(mmltk_backend_ml_cuda
    shared_cuda_event.cpp
    numa_host_tensor.cpp
    tensor_readback.cpp
    detail/torch_cuda_utils.cpp)
mmltk_register_headers(mmltk_backend_ml_cuda PRIVATE
    detail/shared_cuda_event_runtime.inc)
target_include_directories(mmltk_backend_ml_cuda PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
)
target_link_libraries(mmltk_backend_ml_cuda
    PUBLIC
        mmltk::frameworks::gpu
    PRIVATE
        CUDA::cudart
)
mmltk_enable_torch(mmltk_backend_ml_cuda PRIVATE)
mmltk_link_declarations(mmltk_backend_ml_cuda PUBLIC mmltk::backend::ml::torch_dependencies)
mmltk_target_precompiled_headers(mmltk_backend_ml_cuda std torch)

## Register CUDA scope and readback tests with wrapped stream synchronization and asynchronous copy
## calls.
function(mmltk_add_backend_ml_cuda_tests)
    set(tests "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests")
    mmltk_add_catch_suite(mmltk_backend_ml_cuda_tests "backend::ml::cuda::")
    mmltk_register_module_consumers(mmltk_backend_ml_cuda_tests
        ${tests}/cuda_utils.test.cpp)
    mmltk_register_ordinary_sources(mmltk_backend_ml_cuda_tests
        ${tests}/tensor_readback.test.cpp)
    target_link_options(mmltk_backend_ml_cuda_tests PRIVATE "LINKER:--wrap=cudaStreamSynchronize" "LINKER:--wrap=cudaMemcpyAsync")
    target_include_directories(mmltk_backend_ml_cuda_tests PRIVATE
        ${tests}
    )
    target_link_libraries(mmltk_backend_ml_cuda_tests PRIVATE
        mmltk_frameworks_gpu_test_support
        mmltk_backend_ml_torch_test_support
        mmltk::backend::ml::cuda
        CUDA::cudart
    )
    mmltk_enable_native_runtime_rpath(mmltk_backend_ml_cuda_tests)
endfunction()
