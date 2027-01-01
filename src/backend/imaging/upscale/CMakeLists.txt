include(MmltkComponent)

add_library(mmltk_shiftlut_model_format STATIC)
mmltk_configure_component(mmltk_shiftlut_model_format PRIVATE_DECLARATIONS)
mmltk_register_ordinary_sources(mmltk_shiftlut_model_format shiftlut/shiftlut_model_format.cpp)
mmltk_register_headers(mmltk_shiftlut_model_format PUBLIC shiftlut/shiftlut_model_format.h)
mmltk_link_declarations(mmltk_shiftlut_model_format PUBLIC mmltk::common::types)
mmltk_register_header_isolation(mmltk_shiftlut_model_format)

add_library(mmltk_shiftlut_onnx_ops STATIC)
mmltk_configure_component(mmltk_shiftlut_onnx_ops PRIVATE_DECLARATIONS)
mmltk_register_ordinary_sources(mmltk_shiftlut_onnx_ops
    shiftlut/shiftlut_onnx_ops.cpp shiftlut/shiftlut_lookup_cuda.cu)
mmltk_register_headers(mmltk_shiftlut_onnx_ops PUBLIC shiftlut/shiftlut_onnx_ops.h)
mmltk_register_headers(mmltk_shiftlut_onnx_ops PRIVATE shiftlut/shiftlut_lookup_cuda.h)
target_include_directories(mmltk_shiftlut_onnx_ops PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(mmltk_shiftlut_onnx_ops
    PUBLIC CUDA::cudart
    PRIVATE mmltk_shiftlut_model_format mmltk::vendor::onnxruntime)
mmltk_link_declarations(mmltk_shiftlut_onnx_ops PRIVATE mmltk::frameworks::gpu)
mmltk_target_cuda_device_link(mmltk_shiftlut_onnx_ops)
mmltk_register_header_isolation(mmltk_shiftlut_onnx_ops)

find_package(ONNX CONFIG REQUIRED PATHS "${MMLTK_ONNX_ROOT}" NO_DEFAULT_PATH)
find_package(Protobuf REQUIRED)
add_executable(mmltk_shiftlut_model_generator)
mmltk_configure_component(mmltk_shiftlut_model_generator PRIVATE_DECLARATIONS)
mmltk_register_ordinary_sources(mmltk_shiftlut_model_generator shiftlut/shiftlut_model_generator.cpp)
target_compile_definitions(mmltk_shiftlut_model_generator PRIVATE ONNX_ML=1)
target_link_libraries(mmltk_shiftlut_model_generator PRIVATE
    ONNX::onnx "${Protobuf_LIBRARY}" mmltk_shiftlut_onnx_ops
    mmltk_shiftlut_model_format mmltk::vendor::onnxruntime CUDA::cudart)
mmltk_enable_native_runtime_rpath(mmltk_shiftlut_model_generator)

mmltk_add_static_component(mmltk::backend::imaging::upscale)

mmltk_register_retained_module_providers(
    mmltk_backend_imaging_upscale image_upscaler.cppm)
mmltk_register_module_consumers(
    mmltk_backend_imaging_upscale
    image_upscaler.cpp
    image_upscaler_onnx.cpp
    image_upscaler_runtime.cpp
    image_upscaler_tensorrt.cpp
)
mmltk_register_ordinary_sources(
    mmltk_backend_imaging_upscale
    image_upscaler_cuda.cu
    image_upscaler_nis.cu)
mmltk_register_headers(mmltk_backend_imaging_upscale PRIVATE
    detail/image_upscaler_cuda.h
    detail/image_upscaler_internal.h
    detail/image_upscaler_request_tile.h
    detail/image_upscaler_nis.h
    detail/image_upscaler_nis_coefficients.h
)
mmltk_register_headers(mmltk_backend_imaging_upscale PUBLIC upscale_execution.h upscale_geometry.h)
target_sources(mmltk_backend_imaging_upscale PRIVATE
    export_shiftlut_lut_onnx.py
    assets/ShiftLUT_fp32.onnx
    assets/RealPLKSR_fp16.onnx
)
target_include_directories(mmltk_backend_imaging_upscale PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
)
target_link_libraries(mmltk_backend_imaging_upscale
    PRIVATE
        mmltk::backend::ml::runtime
        CUDA::cudart
        mmltk::common::io
        mmltk::common::logging
        mmltk::common::system
        mmltk::common::types
        mmltk::frameworks::gpu
        mmltk::vendor::onnxruntime
        mmltk::vendor::tensorrt_nvinfer
        mmltk_shiftlut_onnx_ops
)
mmltk_link_declarations(mmltk_backend_imaging_upscale PUBLIC
    mmltk::frameworks::gpu
    mmltk::frameworks::reflection)
mmltk_link_declarations(mmltk_backend_imaging_upscale PRIVATE
    mmltk_shiftlut_model_format)
# Ordinary declarations are checked by the ordinary C++ isolation target.
# The device-only implementation header belongs to NVCC's source set below.
mmltk_register_header_isolation(mmltk_backend_imaging_upscale)
mmltk_register_headers(mmltk_backend_imaging_upscale PRIVATE
    detail/image_normalization.cuh
    detail/image_upscaler_nis_device.cuh)
mmltk_target_cuda_device_link(mmltk_backend_imaging_upscale)

install(
    FILES
        "${CMAKE_CURRENT_SOURCE_DIR}/assets/ShiftLUT_fp32.onnx"
        "${CMAKE_CURRENT_SOURCE_DIR}/assets/RealPLKSR_fp16.onnx"
    DESTINATION "models"
)

## Register CUDA reference comparisons and model-format checks for ShiftLUT and NIS with the ONNX
## dependencies.
function(mmltk_add_backend_imaging_upscale_tests)
    set(tests "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests")
    find_package(ONNX CONFIG REQUIRED PATHS "${MMLTK_ONNX_ROOT}" NO_DEFAULT_PATH)
    find_package(Protobuf REQUIRED)
    mmltk_add_catch_suite(mmltk_backend_imaging_upscale_tests "backend::imaging::upscale::")
    mmltk_register_ordinary_sources(mmltk_backend_imaging_upscale_tests
        ${tests}/shiftlut_model_format.test.cpp
        ${tests}/shiftlut_lookup.test.cpp
        ${tests}/shiftlut_reference.cu
        ${tests}/nis_sharpen.test.cpp
        ${tests}/nis_sharpen_reference.cu)
    mmltk_register_headers(mmltk_backend_imaging_upscale_tests PRIVATE
        ${tests}/shiftlut_reference.h
        ${tests}/nis_sharpen_reference.h)
    target_include_directories(mmltk_backend_imaging_upscale_tests PRIVATE ${CMAKE_CURRENT_FUNCTION_LIST_DIR})
    mmltk_target_cuda_device_link(mmltk_backend_imaging_upscale_tests)
    target_link_libraries(mmltk_backend_imaging_upscale_tests PRIVATE
        mmltk_test_support mmltk::backend::imaging::upscale
        mmltk_shiftlut_onnx_ops mmltk_shiftlut_model_format
        mmltk::vendor::onnxruntime CUDA::cudart ONNX::onnx "${Protobuf_LIBRARY}")
    target_compile_definitions(mmltk_backend_imaging_upscale_tests PRIVATE
        MMLTK_TEST_SOURCE_ROOT="${CMAKE_SOURCE_DIR}" ONNX_ML=1)
endfunction()
