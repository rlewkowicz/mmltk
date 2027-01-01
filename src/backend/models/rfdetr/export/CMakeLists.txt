include(MmltkComponent)

## Installation prefix required to locate the ONNX CMake package.
set(MMLTK_ONNX_ROOT "" CACHE PATH
    "ONNX installation prefix containing lib/cmake/ONNX")
if(NOT MMLTK_ONNX_ROOT OR
   NOT EXISTS "${MMLTK_ONNX_ROOT}/lib/cmake/ONNX/ONNXConfig.cmake")
    message(FATAL_ERROR
        "backend.models.rfdetr.export requires MMLTK_ONNX_ROOT to contain "
        "lib/cmake/ONNX/ONNXConfig.cmake")
endif()

find_path(MMLTK_SYSTEM_PROTOBUF_INCLUDE_DIR
    NAMES google/protobuf/message.h
    HINTS /usr/include /usr/local/include
    NO_DEFAULT_PATH)
find_library(MMLTK_SYSTEM_PROTOBUF_LIBRARY
    NAMES protobuf libprotobuf
    HINTS
        /usr/lib/x86_64-linux-gnu
        /usr/local/lib
        /usr/local/lib64
        /usr/lib64
        /usr/lib
    NO_DEFAULT_PATH)
if(MMLTK_SYSTEM_PROTOBUF_INCLUDE_DIR)
    set(MMLTK_SYSTEM_PROTOBUF_REDIRECT_DIR
        "${CMAKE_BINARY_DIR}/mmltk_system_protobuf")
    file(MAKE_DIRECTORY "${MMLTK_SYSTEM_PROTOBUF_REDIRECT_DIR}")
    file(REMOVE_RECURSE "${MMLTK_SYSTEM_PROTOBUF_REDIRECT_DIR}/google")
    execute_process(
        COMMAND "${CMAKE_COMMAND}" -E create_symlink
            "${MMLTK_SYSTEM_PROTOBUF_INCLUDE_DIR}/google"
            "${MMLTK_SYSTEM_PROTOBUF_REDIRECT_DIR}/google"
        RESULT_VARIABLE _mmltk_protobuf_symlink_result)
    if(NOT _mmltk_protobuf_symlink_result EQUAL 0)
        message(FATAL_ERROR
            "Failed to create the system protobuf include redirect")
    endif()
    ## Pins discovered system protobuf headers for the export dependency graph.
    set(Protobuf_INCLUDE_DIR "${MMLTK_SYSTEM_PROTOBUF_INCLUDE_DIR}"
        CACHE PATH "Pinned system protobuf headers" FORCE)
endif()
if(MMLTK_SYSTEM_PROTOBUF_LIBRARY)
    ## Pins the system protobuf library when discovered.
    set(Protobuf_LIBRARY "${MMLTK_SYSTEM_PROTOBUF_LIBRARY}"
        CACHE FILEPATH "Pinned system protobuf library" FORCE)
endif()
## Selects the system protocol buffer compiler.
set(Protobuf_PROTOC_EXECUTABLE "/usr/bin/protoc" CACHE FILEPATH
    "Pinned protoc executable" FORCE)
find_package(Protobuf REQUIRED)
if(MMLTK_SYSTEM_PROTOBUF_LIBRARY)
    set(MMLTK_PROTOBUF_LIBRARY_TARGET
        "${MMLTK_SYSTEM_PROTOBUF_LIBRARY}")
elseif(Protobuf_LIBRARY)
    set(MMLTK_PROTOBUF_LIBRARY_TARGET "${Protobuf_LIBRARY}")
elseif(Protobuf_LIBRARIES)
    set(MMLTK_PROTOBUF_LIBRARY_TARGET "${Protobuf_LIBRARIES}")
elseif(TARGET protobuf::libprotobuf)
    set(MMLTK_PROTOBUF_LIBRARY_TARGET protobuf::libprotobuf)
else()
    message(FATAL_ERROR
        "backend.models.rfdetr.export could not resolve protobuf")
endif()

list(PREPEND CMAKE_PREFIX_PATH "${MMLTK_ONNX_ROOT}")
find_package(ONNX CONFIG REQUIRED)
foreach(_mmltk_onnx_location_property IN ITEMS
        IMPORTED_LOCATION_RELEASE
        IMPORTED_LOCATION_RELWITHDEBINFO
        IMPORTED_LOCATION_DEBUG
        IMPORTED_LOCATION)
    get_target_property(
        _mmltk_onnx_imported_location
        ONNX::onnx
        ${_mmltk_onnx_location_property})
    if(_mmltk_onnx_imported_location AND
       EXISTS "${_mmltk_onnx_imported_location}")
        get_filename_component(
            _mmltk_onnx_library_dir
            "${_mmltk_onnx_imported_location}" DIRECTORY)
        mmltk_register_runtime_library_directory(
            "${_mmltk_onnx_library_dir}")
        break()
    endif()
endforeach()

## Prepends the system protobuf header redirect or include path with the requested target
## visibility.
function(mmltk_prefer_system_protobuf_headers target visibility)
    if(MMLTK_SYSTEM_PROTOBUF_REDIRECT_DIR)
        target_include_directories("${target}" SYSTEM BEFORE "${visibility}"
            "${MMLTK_SYSTEM_PROTOBUF_REDIRECT_DIR}")
    elseif(Protobuf_INCLUDE_DIRS)
        target_include_directories("${target}" SYSTEM BEFORE "${visibility}"
            ${Protobuf_INCLUDE_DIRS})
    endif()
endfunction()

find_package(PkgConfig REQUIRED)
pkg_check_modules(MMLTK_CALIBRATION_WEBP REQUIRED IMPORTED_TARGET GLOBAL libwebpdemux)
find_package(ZLIB REQUIRED GLOBAL)

mmltk_add_static_component(mmltk::backend::models::rfdetr::export)

mmltk_register_headers(mmltk_backend_models_rfdetr_export PRIVATE calibration/calibration_reader.h calibration/calibration_image.h calibration/quantization_probe.h calibration/quantization_probe_ort.h calibration/quantization_calibration.h deployment_input.h graph/onnx_graph.h graph/onnx_metadata.h precision/precision_graph.h precision/precision_graph_io.h precision/quantization_plan.h)
mmltk_register_module_consumers(mmltk_backend_models_rfdetr_export calibration/calibration_reader.cpp calibration/quantization_probe.cpp precision/precision_graph_io.cpp)
mmltk_register_ordinary_sources(mmltk_backend_models_rfdetr_export calibration/calibration_image.cpp calibration/quantization_calibration.cpp deployment_input.cpp graph/onnx_graph.cpp precision/precision_graph.cpp graph/graph_weights.cpp precision/fp16_graph.cpp precision/quantization_plan.cpp)
mmltk_register_retained_module_providers(mmltk_backend_models_rfdetr_export
    export.cppm
    onnx_lowering.cppm)
mmltk_register_module_consumers(
    mmltk_backend_models_rfdetr_export
    model_export.cpp
    engine_build.cpp
    onnx_lowering.cpp
    graph/onnx_model_io.cpp
)
target_include_directories(mmltk_backend_models_rfdetr_export PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_include_directories(mmltk_backend_models_rfdetr_export
    SYSTEM PRIVATE
        $<TARGET_PROPERTY:ONNX::onnx,INTERFACE_INCLUDE_DIRECTORIES>
)
target_link_libraries(mmltk_backend_models_rfdetr_export
    PUBLIC
        mmltk::backend::ml::runtime
        mmltk::backend::models::rfdetr::contract
        mmltk::backend::models::rfdetr::core
    PRIVATE
        mmltk::backend::ml::cuda
        mmltk::backend::data
        mmltk::backend::imaging::resample
        mmltk::backend::models::rfdetr::augmentation
        mmltk::frameworks::gpu
        mmltk::vendor::onnxruntime
        CUDA::cudart
        PkgConfig::MMLTK_CALIBRATION_WEBP
        ZLIB::ZLIB
        mmltk::backend::media::codec
        mmltk::common::io
        mmltk::common::logging
        mmltk::common::math
        mmltk::common::types
        mmltk::frameworks::serialization
        $<LINK_ONLY:ONNX::onnx>
        ${MMLTK_PROTOBUF_LIBRARY_TARGET}
)
mmltk_prefer_system_protobuf_headers(
    mmltk_backend_models_rfdetr_export PRIVATE)
mmltk_enable_torch(mmltk_backend_models_rfdetr_export PRIVATE)
target_compile_definitions(mmltk_backend_models_rfdetr_export PRIVATE
    ONNX_ML=1
)

## Registers RF-DETR export checks with the native test graph.
function(mmltk_add_backend_models_rfdetr_export_tests)
    mmltk_add_catch_suite(mmltk_backend_models_rfdetr_export_tests "backend::models::rfdetr::export::")
    mmltk_register_module_consumers(
        mmltk_backend_models_rfdetr_export_tests
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/onnx_lowering.test.cpp
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/deployment_graph.test.cpp)
    target_include_directories(mmltk_backend_models_rfdetr_export_tests SYSTEM PRIVATE
        $<TARGET_PROPERTY:ONNX::onnx,INTERFACE_INCLUDE_DIRECTORIES>)
    target_include_directories(
        mmltk_backend_models_rfdetr_export_tests PRIVATE
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}
)
    target_link_libraries(mmltk_backend_models_rfdetr_export_tests PRIVATE
        mmltk_backend_ml_torch_test_support
        mmltk_backend_data_test_support
        mmltk_backend_models_rfdetr_checkpoint_test_support
        mmltk_backend_models_rfdetr_encoder_training_test_support
        mmltk_backend_models_rfdetr_model_config_fixture
        mmltk::backend::models::rfdetr::training
        mmltk::backend::models::rfdetr::export
        mmltk::common::io
        $<LINK_ONLY:ONNX::onnx>
        ${MMLTK_PROTOBUF_LIBRARY_TARGET}
        mmltk::vendor::onnxruntime
        mmltk::backend::ml::torch_dependencies)
    if(BUILD_RFDETR_PYTHON_CHECKPOINT_LOADER)
        target_link_libraries(mmltk_backend_models_rfdetr_export_tests PRIVATE
            mmltk_backend_models_rfdetr_optimizer_test_support
            mmltk_backend_models_rfdetr_training_fixture)
    endif()
    # Observe actual file reads and libstdc++ condition-variable waits only
    # inside the export suite's thread-local calibration fixture.
    target_link_options(mmltk_backend_models_rfdetr_export_tests PRIVATE
        "LINKER:--wrap=pread"
        "LINKER:--wrap=_ZNSt18condition_variable4waitERSt11unique_lockISt5mutexE")
    target_compile_definitions(mmltk_backend_models_rfdetr_export_tests PRIVATE
        ONNX_ML=1
        MMLTK_RFDETR_PYTHON_CHECKPOINT_LOADER=$<IF:$<BOOL:${BUILD_RFDETR_PYTHON_CHECKPOINT_LOADER}>,1,0>)
    mmltk_prefer_system_protobuf_headers(
        mmltk_backend_models_rfdetr_export_tests PRIVATE)
    mmltk_enable_native_runtime_rpath(
        mmltk_backend_models_rfdetr_export_tests)
endfunction()
