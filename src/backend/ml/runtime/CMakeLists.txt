include(MmltkComponent)

## Pins the installation prefix supplying ONNX Runtime GPU headers and shared libraries.
set(MMLTK_ONNXRUNTIME_ROOT "/opt/onnxruntime" CACHE PATH
    "Owned ONNX Runtime installation prefix containing include/ and lib/" FORCE)

if(BUILD_RFDETR_NATIVE)
    find_path(_mmltk_onnxruntime_include
        NAMES onnxruntime_cxx_api.h
        PATHS "${MMLTK_ONNXRUNTIME_ROOT}/include"
        NO_DEFAULT_PATH)
    find_library(_mmltk_onnxruntime_library
        NAMES onnxruntime
        PATHS "${MMLTK_ONNXRUNTIME_ROOT}/lib"
        NO_DEFAULT_PATH)
    if(NOT _mmltk_onnxruntime_include OR NOT _mmltk_onnxruntime_library)
        message(FATAL_ERROR
            "backend.ml.runtime requires ONNX Runtime GPU headers and library")
    endif()

    find_path(_mmltk_tensorrt_include
        NAMES NvInfer.h
        PATHS ${MMLTK_NVIDIA_tensorrt_ROOT}/include
        NO_DEFAULT_PATH)
    find_library(_mmltk_tensorrt_nvinfer
        NAMES nvinfer
        PATHS ${MMLTK_NVIDIA_tensorrt_ROOT}/lib
        NO_DEFAULT_PATH)
    find_library(_mmltk_tensorrt_parser
        NAMES nvonnxparser
        PATHS ${MMLTK_NVIDIA_tensorrt_ROOT}/lib
        NO_DEFAULT_PATH)
    if(NOT _mmltk_tensorrt_include OR NOT _mmltk_tensorrt_nvinfer OR
       NOT _mmltk_tensorrt_parser)
        message(FATAL_ERROR
            "backend.ml.runtime requires TensorRT headers, nvinfer, and nvonnxparser")
    endif()

    ## Expose a discovered shared library through a global imported target with system headers and a
    ## vendor alias.
    function(_mmltk_import_runtime name library headers)
        set(target mmltk_vendor_${name})
        add_library(${target} SHARED IMPORTED GLOBAL)
        set_target_properties(${target} PROPERTIES IMPORTED_LOCATION "${library}")
        target_include_directories(${target} SYSTEM INTERFACE "${headers}")
        add_library(mmltk::vendor::${name} ALIAS ${target})
    endfunction()

    _mmltk_import_runtime(onnxruntime "${_mmltk_onnxruntime_library}" "${_mmltk_onnxruntime_include}")
    _mmltk_import_runtime(tensorrt_nvinfer "${_mmltk_tensorrt_nvinfer}" "${_mmltk_tensorrt_include}")
    _mmltk_import_runtime(tensorrt_parser "${_mmltk_tensorrt_parser}" "${_mmltk_tensorrt_include}")

    get_filename_component(
        _mmltk_onnxruntime_library_dir
        "${_mmltk_onnxruntime_library}" DIRECTORY)
    mmltk_register_runtime_library_directory(
        "${_mmltk_onnxruntime_library_dir}"
        INSTALL_DIRECTORY "${MMLTK_ONNXRUNTIME_ROOT}/lib")
    mmltk_register_runtime_library_directory(
        ${MMLTK_NVIDIA_tensorrt_ROOT}/lib INSTALL_DIRECTORY ${MMLTK_NVIDIA_tensorrt_ROOT}/lib)
endif()

mmltk_add_static_component(mmltk::backend::ml::runtime)
target_link_libraries(mmltk_backend_ml_runtime PUBLIC mmltk::backend::data::catalog mmltk::common::io mmltk::common::math mmltk::frameworks::reflection)

mmltk_register_headers(mmltk_backend_ml_runtime PUBLIC
        analysis_activity.h
        analysis_capture.h
        analysis_catalog.h
        analysis_shape.h
        element_width.h
        analysis_ranking.h
        analysis_storage.h
        analysis_value_count.h
        analysis_provider.h
        analysis_terminal.h
        tensorrt_runtime.h
        backend_factory.h
        detector_execution.h)
target_include_directories(mmltk_backend_ml_runtime
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
)

mmltk_register_ordinary_sources(mmltk_backend_ml_runtime analysis_value_count.cpp)

if(BUILD_RFDETR_NATIVE)
    mmltk_register_headers(mmltk_backend_ml_runtime PUBLIC onnx_cuda_session.h onnx_environment.h tensorrt_context.h)
    mmltk_register_ordinary_sources(
        mmltk_backend_ml_runtime
        analysis_capture.cpp
        backend_factory.cpp
        tensorrt/backend_tensorrt.cpp
        onnx/onnx_cuda_session.cpp
        onnx/onnx_environment.cpp
        runtime_validation.cpp
        tensorrt/tensorrt_context.cpp
        tensorrt/tensorrt_runtime.cpp
        tensorrt/tensorrt_timing_cache.cpp)
    mmltk_register_module_consumers(
        mmltk_backend_ml_runtime onnx/backend_onnx.cpp)
    mmltk_register_headers(mmltk_backend_ml_runtime PRIVATE tensorrt/tensorrt_engine_access.h tensorrt/tensorrt_errors.h)
    target_link_libraries(mmltk_backend_ml_runtime
        PUBLIC
            CUDA::cudart
            mmltk::vendor::onnxruntime
        PRIVATE
            mmltk::frameworks::process
            mmltk::common::logging
            mmltk::frameworks::gpu
            mmltk::vendor::tensorrt_nvinfer
            mmltk::vendor::tensorrt_parser
    )
endif()
mmltk_register_header_isolation(mmltk_backend_ml_runtime)
