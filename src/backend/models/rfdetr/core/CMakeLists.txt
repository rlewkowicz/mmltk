include(MmltkComponent)

if(BUILD_RFDETR_PYTHON_CHECKPOINT_LOADER)
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    set(MMLTK_RFDETR_PYTHON_CHECKPOINT_BRIDGE_SOURCE
        "${CMAKE_SOURCE_DIR}/src/backend/models/rfdetr/training/rfdetr_checkpoint_bridge.py")
    if(NOT EXISTS "${MMLTK_RFDETR_PYTHON_CHECKPOINT_BRIDGE_SOURCE}")
        message(FATAL_ERROR
            "Missing RF-DETR Python checkpoint bridge: "
            "${MMLTK_RFDETR_PYTHON_CHECKPOINT_BRIDGE_SOURCE}")
    endif()
    ## Cache the checked Python checkpoint bridge location for dependent targets.
    set(MMLTK_RFDETR_PYTHON_CHECKPOINT_BRIDGE_SOURCE
        "${MMLTK_RFDETR_PYTHON_CHECKPOINT_BRIDGE_SOURCE}" CACHE INTERNAL
        "RF-DETR Python checkpoint bridge" FORCE)
endif()

## Expose the Python executable and bridge source to a target with the requested visibility.
function(mmltk_enable_python_checkpoint_loader target visibility)
    target_compile_definitions("${target}" "${visibility}"
        MMLTK_RFDETR_PYTHON_EXECUTABLE="${Python3_EXECUTABLE}"
        MMLTK_RFDETR_PYTHON_CHECKPOINT_BRIDGE_SOURCE="${MMLTK_RFDETR_PYTHON_CHECKPOINT_BRIDGE_SOURCE}")
endfunction()

mmltk_add_static_component(mmltk::backend::models::rfdetr::core)
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    # GCC 16 misdiagnoses Torch compiled_autograd's tagged IValue packing.
    # LTO can merge its inline definitions with differently diagnosed consumers,
    # so keep these custom Function instantiations outside cross-unit LTO as
    # well as suppressing the vendor false positive in their own compilation.
    set_source_files_properties(layers/linear.cpp layers/segmentation_depthwise.cpp layers/synchronized_batch_norm.cpp PROPERTIES
        COMPILE_OPTIONS "-Wno-stringop-overflow;-Wno-null-dereference;-fno-lto")
endif()

mmltk_register_retained_module_providers(mmltk_backend_models_rfdetr_core dataset_limit_resolution.cppm)
mmltk_register_headers(mmltk_backend_models_rfdetr_core PUBLIC
        artifact_publication.h
        layers/batch_moments.h
        layers/batch_norm_layer.h
        class_artifact.h
        class_layout.h
        evaluation.h
        evaluator.h
        model_info.h
        model_fwd.h
        model_state.h
        model_tensors.h
        model.h
        artifacts/model_state_load.h
        artifacts/encoder_pretraining.h
        runtime.h
        supervision/criterion_terms.h
        detection_types.h
        detection_statistics.h
        detection/detail/detection_sampling.h
        matching/lsap_scratch.h
        detection/detail/mask_pack_cuda.h
        matching/matcher_workspace.h
        compilation/traced_graph.h
        layers/detail/synchronized_batch_norm.h
        reflected_tensor_packet.h
        keypoints/keypoint_prediction.h
        keypoint_layout.h
        detection_ops.h
        sample_output.h
        execution_precision.h
        dataset_batch_lease.h
        inference_lanes.h
        postprocess.h
        gpu_batch_preprocessor.h)
mmltk_register_headers(mmltk_backend_models_rfdetr_core PRIVATE artifacts/detail/class_artifact_files.h)
mmltk_register_module_consumers(mmltk_backend_models_rfdetr_core model.cpp runtime.cpp)
mmltk_register_ordinary_sources(
    mmltk_backend_models_rfdetr_core
    artifacts/artifact_publication.cpp
    artifacts/class_artifact.cpp
    artifacts/class_tensor_axes.cpp
    artifacts/class_layout.cpp
    model_info.cpp
    inference_lanes.cpp
    artifacts/python_checkpoint_bridge.cpp
    artifacts/model_state.cpp
    artifacts/encoder_pretraining.cpp
    supervision/training_mask_loss.cpp)
mmltk_register_module_consumers(
    mmltk_backend_models_rfdetr_core
    evaluator.cpp
    detection/detection_ops.cpp
    detection/detection_types.cpp
    matching/matcher_workspace.cpp
    detection/draw.cpp
    detection/mask_pack_cuda_wrapper.cpp
    compilation/selective_compilation.cpp
    compilation/tensor_trace.cpp
    layers/modules.cpp
    detection/postprocess.cpp
    supervision/training_supervision.cpp)
mmltk_register_ordinary_sources(
    mmltk_backend_models_rfdetr_core
    layers/dino_backbone.cpp
    layers/synchronized_batch_norm.cpp
    layers/pe_core_backbone.cpp
    layers/position_embedding.cpp
    keypoints/keypoint_head.cpp
    keypoints/keypoint_layout.cpp
    keypoints/keypoint_ops.cpp
    keypoints/keypoint_evaluation.cpp
    layers/decoder_attention.cpp
    layers/linear.cpp
    layers/segmentation_depthwise.cpp
    gpu_batch_preprocessor.cpp
    detection/detection_geometry.cpp
    nested_tensor.cpp
    matching/detr_matcher_cuda.cu
    detection/postprocess_select_cuda.cu
    supervision/training_mask_ops_cuda_wrapper.cpp
    supervision/training_mask_ops_cuda.cu)
mmltk_register_headers(mmltk_backend_models_rfdetr_core PRIVATE
    compilation/selective_compilation.h
    compilation/tensor_trace.h
    layers/detail/backbone.h
    layers/detail/position_embedding.h
    keypoints/keypoint_head.h
    keypoints/keypoint_ops.h
    layers/detail/decoder_attention.h
    detection/detail/semantic_sampling.h
    supervision/training_mask_loss.h
    compilation/traced_loss_cache.h
    compilation/export_trace.h
    layers/detail/linear.h
    matching/detr_matcher_cuda.h
    detection/detail/postprocess_select_cuda.h
    detection/detail/detection_geometry.h
    artifacts/detail/class_tensor_axes.h
    layers/detail/modules_technical.h
    layers/detail/segmentation_depthwise.h
    supervision/training_mask_ops_cuda.h
    supervision/training_mask_ops_cuda_launch.h
    supervision/training_supervision.h
)
mmltk_register_header_isolation(mmltk_backend_models_rfdetr_core)

# ATen's inline parallel_for needs OpenMP here to start the helper team
# before the training thread narrows its CPU affinity to a single lane.
find_package(OpenMP REQUIRED COMPONENTS CXX)
set_source_files_properties(runtime.cpp PROPERTIES COMPILE_OPTIONS "${OpenMP_CXX_FLAGS}")

if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    # GCC 16 diagnoses a null dereference inside PyTorch's inlined IValue
    # dictionary hash even though the library guards the pointer invariant.
    # Keep the exception on this one Torch-heavy implementation unit.
    set_source_files_properties(model.cpp PROPERTIES
        COMPILE_OPTIONS "-Wno-null-dereference"
    )
endif()

target_include_directories(mmltk_backend_models_rfdetr_core PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}

    ${CMAKE_SOURCE_DIR}/third_party/spdmon/include
)
target_link_libraries(mmltk_backend_models_rfdetr_core
    PUBLIC
        mmltk::backend::data
        mmltk::backend::ml::cuda
        mmltk::backend::models::rfdetr::contract
        mmltk::common::concurrency
        mmltk::common::io
        mmltk::common::types
        mmltk::frameworks::gpu
    PRIVATE
        "$<LINK_ONLY:OpenMP::OpenMP_CXX>"
        mmltk::backend::ml::torch_archive_cbor
        mmltk::backend::imaging::primitives
        mmltk::backend::imaging::raster
        mmltk::backend::models::rfdetr::augmentation
        mmltk::backend::ml::layers
        mmltk::backend::ml::ops
        mmltk::backend::ml::runtime
        mmltk::common::logging
        mmltk::common::math
        mmltk::common::system
        mmltk::frameworks::process
        mmltk::frameworks::reflection
        mmltk::frameworks::serialization
        CUDA::cudart
        nlohmann_json
        stb
)
mmltk_link_declarations(mmltk_backend_models_rfdetr_core PUBLIC mmltk::backend::ml::runtime)
mmltk_enable_torch(mmltk_backend_models_rfdetr_core PUBLIC)
if(BUILD_RFDETR_PYTHON_CHECKPOINT_LOADER)
    mmltk_enable_python_checkpoint_loader(
        mmltk_backend_models_rfdetr_core PRIVATE)
endif()
target_compile_definitions(mmltk_backend_models_rfdetr_core PRIVATE
    MMLTK_RFDETR_PYTHON_CHECKPOINT_LOADER=$<IF:$<BOOL:${BUILD_RFDETR_PYTHON_CHECKPOINT_LOADER}>,1,0>
)
mmltk_target_cuda_device_link(mmltk_backend_models_rfdetr_core)

mmltk_target_precompiled_headers(mmltk_backend_models_rfdetr_core std linux torch)

## Register core model tests and their RF-DETR runtime dependencies.
function(mmltk_add_backend_models_rfdetr_core_tests)
    set(tests "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests")
    mmltk_add_header_component(mmltk_backend_models_rfdetr_model_config_fixture
        HEADERS ${tests}/model_config_fixture.h
        LINK mmltk::backend::models::rfdetr::contract)

    mmltk_add_header_component(mmltk_backend_models_rfdetr_model_state_fixture
        HEADERS
            ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../training/tests/model_state_fixture.h
            ${tests}/checkpoint_fixture_support/checkpoint_fixture_support.h
            ${tests}/checkpoint_fixture_support/checkpoint_envelope.h
        LINK mmltk::backend::models::rfdetr::core)

    mmltk_add_header_component(mmltk_backend_models_rfdetr_training_fixture
        HEADERS ${tests}/training_fixture.h
        LINK
            mmltk::backend::models::rfdetr::core
            mmltk::common::system
            mmltk_backend_ml_torch_test_support
        DECLARATIONS mmltk_backend_models_rfdetr_model_state_fixture)

    add_library(mmltk_backend_models_rfdetr_class_artifact_test_support STATIC EXCLUDE_FROM_ALL
        ${tests}/class_artifact_fixture.cpp)
    mmltk_configure_component(mmltk_backend_models_rfdetr_class_artifact_test_support PRIVATE_DECLARATIONS)
    mmltk_register_headers(mmltk_backend_models_rfdetr_class_artifact_test_support PUBLIC ${tests}/class_artifact_fixture.h)
    target_link_libraries(mmltk_backend_models_rfdetr_class_artifact_test_support PUBLIC
        mmltk::backend::models::rfdetr::core
        mmltk::backend::models::rfdetr::contract
        mmltk::common::io
        Catch2::Catch2
        PRIVATE ONNX::onnx "${Protobuf_LIBRARY}")
    mmltk_register_header_isolation(mmltk_backend_models_rfdetr_class_artifact_test_support)

    add_library(mmltk_backend_models_rfdetr_checkpoint_test_support STATIC EXCLUDE_FROM_ALL)
    mmltk_configure_component(mmltk_backend_models_rfdetr_checkpoint_test_support PRIVATE_DECLARATIONS)
    mmltk_register_ordinary_sources(mmltk_backend_models_rfdetr_checkpoint_test_support
        ${tests}/checkpoint_fixture_support/oracle_archive.cpp)
    set(checkpoint_fixture_headers
        ${tests}/checkpoint_fixture_support/oracle_archive.h)
    target_link_libraries(mmltk_backend_models_rfdetr_checkpoint_test_support
        PUBLIC mmltk::backend::ml::torch nlohmann_json
        PRIVATE mmltk::common::io)
    if(BUILD_RFDETR_PYTHON_CHECKPOINT_LOADER)
        mmltk_add_test_child(mmltk_backend_models_rfdetr_checkpoint_test_support mmltk_rfdetr_checkpoint_envelope
            ${tests}/checkpoint_fixture_support/checkpoint_envelope.cpp)
        mmltk_link_python_fixture(mmltk_rfdetr_checkpoint_envelope)
        mmltk_register_ordinary_sources(
            mmltk_backend_models_rfdetr_checkpoint_test_support
            ${tests}/checkpoint_fixture_support/upstream_oracle_fixture.cpp)
        mmltk_register_module_consumers(
            mmltk_backend_models_rfdetr_checkpoint_test_support
            ${tests}/checkpoint_fixture_support/checkpoint_fixture_support.cpp
            ${tests}/checkpoint_fixture_support/parity_fixture_support.cpp)
        mmltk_register_headers(mmltk_backend_models_rfdetr_checkpoint_test_support PRIVATE
            ${tests}/asset_cache_support.h
            ${tests}/checkpoint_fixture_support/parity_fixture_support.h)
        list(APPEND checkpoint_fixture_headers
            ${tests}/checkpoint_fixture_support/upstream_oracle_fixture.h)
        target_include_directories(
            mmltk_backend_models_rfdetr_checkpoint_test_support
            PRIVATE ${CMAKE_CURRENT_FUNCTION_LIST_DIR})
        target_link_libraries(
            mmltk_backend_models_rfdetr_checkpoint_test_support
            PUBLIC
                mmltk::backend::models::rfdetr::core
                mmltk::backend::models::rfdetr::contract
            PRIVATE mmltk_backend_models_rfdetr_training_fixture)
        mmltk_link_declarations(mmltk_backend_models_rfdetr_checkpoint_test_support PRIVATE
            mmltk_backend_models_rfdetr_model_state_fixture)
    endif()
    mmltk_register_headers(mmltk_backend_models_rfdetr_checkpoint_test_support PUBLIC ${checkpoint_fixture_headers})
    mmltk_register_header_isolation(mmltk_backend_models_rfdetr_checkpoint_test_support)

    set(sources
        ${tests}/compilation/selective_compilation.test.cpp
        ${tests}/compilation/full_compilation.test.cpp
        ${tests}/parity/upstream_training_parity.test.cpp
        ${tests}/evaluator.test.cpp
        ${tests}/matcher_workspace.test.cpp
        ${tests}/layers/native_ops.test.cpp
        ${tests}/class_layout.test.cpp
        ${tests}/training_supervision.test.cpp)
    if(BUILD_RFDETR_PYTHON_CHECKPOINT_LOADER)
        list(APPEND sources
            ${tests}/parity/native_integration.test.cpp
            ${tests}/parity/upstream_model_parity.test.cpp)
    endif()
    mmltk_add_catch_suite(mmltk_backend_models_rfdetr_core_tests "backend::models::rfdetr::core::")
    mmltk_register_ordinary_sources(mmltk_backend_models_rfdetr_core_tests
        ${tests}/layers/synchronized_batch_norm.test.cpp
        ${CMAKE_SOURCE_DIR}/tools/oracle/native_catalog.cpp
        ${tests}/parity/oracle_archive.test.cpp
        ${tests}/layers/encoder_pretraining.test.cpp
        ${tests}/layers/position_embedding.test.cpp
        ${tests}/inference_lanes.test.cpp)
    mmltk_register_module_consumers(
        mmltk_backend_models_rfdetr_core_tests ${sources})
    target_include_directories(mmltk_backend_models_rfdetr_core_tests PRIVATE
        ${CMAKE_SOURCE_DIR}/tools
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}
        ${tests})
    target_link_libraries(mmltk_backend_models_rfdetr_core_tests PRIVATE
        mmltk::backend::imaging::resample
        mmltk_backend_models_rfdetr_checkpoint_test_support
        mmltk_backend_models_rfdetr_model_config_fixture
        mmltk_backend_models_rfdetr_training_fixture
        mmltk::backend::models::rfdetr::augmentation
        mmltk_common_system_test_support
        mmltk_frameworks_gpu_test_support
        mmltk_backend_ml_torch_test_support
        mmltk::frameworks::serialization
        mmltk_backend_data_test_support
        nlohmann_json
        mmltk::backend::models::rfdetr::contract
        mmltk::backend::models::rfdetr::core
        mmltk::common::io
        mmltk::common::system
        mmltk::backend::ml::torch_dependencies
        CUDA::cudart)
    target_compile_definitions(mmltk_backend_models_rfdetr_core_tests PRIVATE
        MMLTK_RFDETR_PYTHON_CHECKPOINT_LOADER=$<IF:$<BOOL:${BUILD_RFDETR_PYTHON_CHECKPOINT_LOADER}>,1,0>)
    if(BUILD_RFDETR_PYTHON_CHECKPOINT_LOADER)
        add_dependencies(
            mmltk_backend_models_rfdetr_core_tests
            mmltk_entrypoints_tools_onnx_info)
        target_link_libraries(
            mmltk_backend_models_rfdetr_core_tests PRIVATE
            mmltk_entrypoints_cli_test_support
            mmltk::backend::models::rfdetr::export)
    endif()
    mmltk_target_cuda_architectures(
        mmltk_backend_models_rfdetr_core_tests)
    mmltk_enable_native_runtime_rpath(
        mmltk_backend_models_rfdetr_core_tests)
endfunction()
