include(MmltkComponent)

add_library(mmltk_backend_models_rfdetr_inference STATIC)
add_library(
    mmltk::backend::models::rfdetr::inference
    ALIAS mmltk_backend_models_rfdetr_inference
)
mmltk_configure_component(
    mmltk_backend_models_rfdetr_inference PUBLIC_DECLARATIONS)

foreach(_mmltk_inference_module IN ITEMS
        rfdetr_analysis_provider.cppm
        rfdetr_runtime_backend.cppm
        predict.cppm
        inference_loader.cppm)
    mmltk_register_retained_module_providers(
        mmltk_backend_models_rfdetr_inference "${_mmltk_inference_module}")
endforeach()
mmltk_register_retained_module_implementation_units(
    mmltk_backend_models_rfdetr_inference
    rfdetr_analysis_provider.cpp
    rfdetr_runtime_backend.cpp
    predict.cpp
    inference_loader.cpp
)
mmltk_register_public_headers(
    mmltk_backend_models_rfdetr_inference
    BASE_DIRS ${CMAKE_SOURCE_DIR}
    FILES
        prediction_delivery.h
        validate.h
        evaluation.h)
mmltk_register_retained_module_importers(
    mmltk_backend_models_rfdetr_inference
    validate.cpp
    evaluation.cpp
    native_inference_lane.cpp)
mmltk_register_ordinary_sources(mmltk_backend_models_rfdetr_inference prediction_count.cpp analysis_delivery.cpp)
mmltk_register_private_headers(mmltk_backend_models_rfdetr_inference analysis_delivery.h native_inference_lane.h prediction_count.h prediction_capacity.h prediction_raw_preparation.h runtime_input.h)
mmltk_register_header_isolation(mmltk_backend_models_rfdetr_inference)
target_include_directories(mmltk_backend_models_rfdetr_inference PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}

)
target_link_libraries(mmltk_backend_models_rfdetr_inference
    PUBLIC
        mmltk::backend::ml::runtime
        mmltk::backend::models::rfdetr::contract
        mmltk::backend::models::rfdetr::core
    PRIVATE
        mmltk::backend::media::video
        mmltk::backend::models::rfdetr::export
        mmltk::common::io
        mmltk::backend::data
        mmltk::backend::imaging::primitives
        mmltk::backend::imaging::resample
        mmltk::backend::imaging::raster
        mmltk::backend::ml::cuda
        mmltk::common::concurrency
        mmltk::common::logging
        mmltk::common::math
        mmltk::common::types
        mmltk::frameworks::gpu
        mmltk::frameworks::reflection
        CUDA::cudart
        nlohmann_json
        stb
)
mmltk_link_declarations(mmltk_backend_models_rfdetr_inference PUBLIC mmltk::backend::media::video)
mmltk_link_declarations(mmltk_backend_models_rfdetr_inference PRIVATE mmltk::backend::models::rfdetr::augmentation)
mmltk_enable_torch(mmltk_backend_models_rfdetr_inference PRIVATE)

function(mmltk_add_backend_models_rfdetr_inference_tests)
    add_executable(mmltk_backend_models_rfdetr_inference_tests
        EXCLUDE_FROM_ALL)
    mmltk_register_retained_module_importers(
        mmltk_backend_models_rfdetr_inference_tests
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/eval_sample_writer.test.cpp
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/model_artifact_resolution.test.cpp
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/prediction_json.test.cpp
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/prediction_session.test.cpp
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/class_layout_roundtrip.test.cpp)
    mmltk_configure_component(
        mmltk_backend_models_rfdetr_inference_tests PRIVATE_DECLARATIONS)
            target_link_libraries(
        mmltk_backend_models_rfdetr_inference_tests PRIVATE
        mmltk_backend_ml_torch_test_support
        mmltk::backend::media::live
        mmltk_backend_models_rfdetr_class_artifact_test_support
        mmltk_backend_models_rfdetr_encoder_training_test_support
        mmltk_frameworks_gpu_test_support
        mmltk::backend::models::rfdetr::training
        mmltk_entrypoints_cli_test_support
        mmltk_backend_data_test_support
        mmltk::backend::ml::cuda
        mmltk::backend::ml::runtime
        mmltk::backend::models::rfdetr::inference
        mmltk::backend::imaging::raster
        mmltk::backend::models::rfdetr::export
        mmltk::common::io
        mmltk::backend::ml::torch_dependencies
        CUDA::cudart
        mmltk::vendor::onnxruntime
        mmltk::vendor::tensorrt_nvinfer
        ONNX::onnx "${Protobuf_LIBRARY}"
        nlohmann_json)
    target_link_libraries(mmltk_backend_models_rfdetr_inference_tests PRIVATE mmltk::backend::models::rfdetr::augmentation)
    # --wrap needs an undefined ELF reference. Compile the canonical lane
    # source into this test without LTO; its definitions satisfy the archive's
    # references, while the product archive retains full optimization.
    mmltk_register_ordinary_sources(mmltk_backend_models_rfdetr_inference_tests
        "${CMAKE_SOURCE_DIR}/src/backend/ml/runtime/backend_tensorrt.cpp")
    set_property(SOURCE "${CMAKE_SOURCE_DIR}/src/backend/ml/runtime/backend_tensorrt.cpp"
        TARGET_DIRECTORY mmltk_backend_models_rfdetr_inference_tests APPEND PROPERTY COMPILE_OPTIONS "-fno-lto")
    target_link_options(mmltk_backend_models_rfdetr_inference_tests PRIVATE
        "LINKER:--wrap=cudaEventCreateWithFlags" "LINKER:--wrap=cudaEventSynchronize"
        "LINKER:--wrap=cudaEventRecord" "LINKER:--wrap=OrtGetApiBase"
        "LINKER:--wrap=cudaStreamSynchronize" "LINKER:--wrap=cudaStreamWaitEvent"
        # Scope a vendor report to the fresh lane's EngineErrors::clear() before its first real enqueue.
        "LINKER:--wrap=_ZN5mmltk7backend2ml7runtime6detail12EngineErrors5clearEv"
        "LINKER:--wrap=cudaPeekAtLastError"
        "LINKER:--wrap=cudaStreamBeginCapture" "LINKER:--wrap=cudaStreamEndCapture"
        "LINKER:--wrap=cudaGraphInstantiate" "LINKER:--wrap=cudaGraphLaunch" "LINKER:--wrap=cudaGraphExecDestroy"
        "LINKER:--wrap=cuCtxGetCurrent" "LINKER:--wrap=cuCtxSetCurrent")
    mmltk_target_cuda_architectures(
        mmltk_backend_models_rfdetr_inference_tests)
    if(BUILD_RFDETR_PYTHON_CHECKPOINT_LOADER)
        target_link_libraries(mmltk_backend_models_rfdetr_inference_tests PRIVATE
            mmltk_backend_models_rfdetr_checkpoint_test_support)
    endif()
    target_compile_definitions(mmltk_backend_models_rfdetr_inference_tests PRIVATE
        MMLTK_RFDETR_PYTHON_CHECKPOINT_LOADER=$<IF:$<BOOL:${BUILD_RFDETR_PYTHON_CHECKPOINT_LOADER}>,1,0>)
    mmltk_enable_native_runtime_rpath(
        mmltk_backend_models_rfdetr_inference_tests)
    catch_discover_tests(mmltk_backend_models_rfdetr_inference_tests
        TEST_PREFIX "backend::models::rfdetr::inference::"
        DISCOVERY_MODE PRE_TEST ADD_TAGS_AS_LABELS)

    add_executable(mmltk_rfdetr_profile_runner EXCLUDE_FROM_ALL)
    mmltk_configure_component(
        mmltk_rfdetr_profile_runner PRIVATE_DECLARATIONS)
    mmltk_register_retained_module_importers(
        mmltk_rfdetr_profile_runner
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/rfdetr_profile_runner.cpp)
    target_link_libraries(mmltk_rfdetr_profile_runner PRIVATE
        mmltk::backend::models::rfdetr::augmentation
        mmltk::backend::models::rfdetr::inference
        mmltk::backend::media::live
        mmltk::backend::data
        mmltk::backend::ml::cuda
        mmltk::backend::ml::torch_dependencies
        mmltk::frameworks::gpu
        mmltk::common::logging
        mmltk::common::system
        mmltk::common::types
        CUDA::cudart
        nlohmann_json
        mmltk_test_support)
    mmltk_target_cuda_architectures(mmltk_rfdetr_profile_runner)
    mmltk_enable_native_runtime_rpath(mmltk_rfdetr_profile_runner)
endfunction()
