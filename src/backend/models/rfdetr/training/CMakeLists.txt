include(MmltkComponent)

## Install-relative directory for the optional Python checkpoint import bridge.
set(MMLTK_INSTALL_PYTHONDIR
    "${CMAKE_INSTALL_DATADIR}/mmltk/python" CACHE STRING
    "Install-relative directory for Python bridge scripts")
if(BUILD_RFDETR_PYTHON_CHECKPOINT_LOADER)
    install(FILES "${MMLTK_RFDETR_PYTHON_CHECKPOINT_BRIDGE_SOURCE}"
        DESTINATION "${MMLTK_INSTALL_PYTHONDIR}"
        RENAME "rfdetr_checkpoint_bridge.py")
endif()

mmltk_add_static_component(mmltk::backend::models::rfdetr::training)

mmltk_register_headers(mmltk_backend_models_rfdetr_training PUBLIC
        training_partition.h
        train.h
        training_observation.h
        telemetry_writer.h
        checkpoint.h)
mmltk_register_headers(mmltk_backend_models_rfdetr_training PRIVATE evaluation/evaluation_runtime.h)
mmltk_register_module_consumers(
    mmltk_backend_models_rfdetr_training
    checkpoint/checkpoint.cpp
    checkpoint/checkpoint_io.cpp
    evaluation/evaluation_run_owner.cpp
    evaluation/evaluation_runtime.cpp
    input/gpu_augment.cpp
    input/target_builder.cpp
    train.cpp
    training_lanes.cpp
    training_model.cpp
    checkpoint/training_snapshot.cpp)
mmltk_register_ordinary_sources(
    mmltk_backend_models_rfdetr_training
    input/compiled_target_dma.cu
    distributed/training_card_exchange.cpp
    distributed/training_normalization.cpp
    distributed/training_batch_balance.cpp
    distributed/training_distributed.cpp
    checkpoint/training_session_checkpoint.cpp
    checkpoint/training_artifact.cpp
    checkpoint/training_checkpoint_inspection.cpp
    checkpoint/model_merging.cpp
    distributed/training_gradient_reducer.cpp
    input/training_data_plan.cpp
    input/training_sources.cpp
    optimization/training_schedule.cpp
    optimization/native_optimizer.cpp
    distributed/training_partition.cpp
    telemetry/training_metrics.cpp
    optimization/training_ops.cpp
    checkpoint/training_continuation.cpp
    optimization/model_ema.cpp
    telemetry/telemetry_writer.cpp)
mmltk_register_headers(mmltk_backend_models_rfdetr_training PRIVATE
    distributed/detail/training_card_exchange.h
    distributed/detail/training_collective.h
    detail/training_publication_timing.h
    distributed/detail/training_normalization.h
    distributed/detail/training_normalization_state.h
    distributed/detail/training_batch_balance.h
    distributed/detail/training_distributed.h
    detail/training_model.h
    checkpoint/detail/model_merging.h
    checkpoint/detail/training_session_checkpoint.h
    detail/training_identity_v1.h
    checkpoint/detail/training_artifact.h
    checkpoint/detail/training_document.h
    distributed/detail/training_gradient_reducer.h
    input/detail/training_data_plan.h
    input/detail/training_sources.h
    input/detail/training_data_state.h
    optimization/training_schedule.h
    optimization/training_epoch_policy.h
    input/detail/compiled_target_dma.h
    input/detail/target_builder_private.h
    input/detail/gpu_augment_private.h
    optimization/native_optimizer_private.h
    detail/training_scalar_packet.h
    optimization/training_ops_private.h
    checkpoint/detail/training_continuation.h
    optimization/model_ema.h
    checkpoint/detail/checkpoint_private.h
    detail/training_step.h
    detail/training_lanes.h
    checkpoint/detail/training_snapshot.h
    telemetry/training_metric_state.h
    telemetry/training_metrics.h)
mmltk_register_header_isolation(mmltk_backend_models_rfdetr_training)
target_include_directories(mmltk_backend_models_rfdetr_training PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}

    ${CMAKE_SOURCE_DIR}/third_party/spdmon/include
)
target_link_libraries(mmltk_backend_models_rfdetr_training
    PUBLIC
        mmltk::backend::data
        mmltk::backend::models::rfdetr::contract
        mmltk::backend::models::rfdetr::core
        mmltk::common::fd
        mmltk::common::system
        mmltk::frameworks::reflection
    PRIVATE
        mmltk::backend::models::rfdetr::export
        mmltk::backend::ml::torch_archive_cbor
        mmltk::backend::models::rfdetr::augmentation
        mmltk::backend::ml::cuda
        mmltk::backend::ml::layers
        mmltk::backend::ml::runtime
        mmltk::common::concurrency
        mmltk::common::io
        mmltk::common::logging
        mmltk::common::math
        mmltk::common::types
        mmltk::frameworks::gpu
        mmltk::frameworks::process
        mmltk::frameworks::serialization
        CUDA::cudart
        nlohmann_json
)
mmltk_target_cuda_device_link(mmltk_backend_models_rfdetr_training)
mmltk_enable_torch(mmltk_backend_models_rfdetr_training PRIVATE)

mmltk_target_precompiled_headers(mmltk_backend_models_rfdetr_training std linux torch)

## Makes the encoder training fixture available with compiled data and reflection test dependencies.
function(mmltk_add_backend_models_rfdetr_encoder_training_test_support)
    mmltk_add_header_component(mmltk_backend_models_rfdetr_encoder_training_test_support
        HEADERS ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/encoder_training_fixture.h
        LINK
            mmltk::backend::models::rfdetr::contract
            mmltk_backend_data_test_support
            mmltk::common::io
            mmltk::frameworks::reflection
            Catch2::Catch2)
endfunction()

## Exposes optimizer fixtures linked to native training, model and CUDA support.
function(mmltk_add_backend_models_rfdetr_optimizer_test_support)
    mmltk_add_header_component(mmltk_backend_models_rfdetr_optimizer_test_support
        HEADERS ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/optimizer_fixture.h
        LINK
            mmltk::backend::models::rfdetr::training
            mmltk::backend::models::rfdetr::core
            mmltk::backend::ml::cuda)
endfunction()

## Registers training suites, distributed worker fixtures and the profiling runner.
function(mmltk_add_backend_models_rfdetr_training_tests)
    set(tests "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests")
    mmltk_add_header_component(mmltk_backend_models_rfdetr_distributed_training_fixture
        HEADERS
            ${tests}/distributed/distributed_launch.h
            ${tests}/distributed/training_gradient_fixture.h
            ${tests}/checkpoint/training_continuation_fixture.h
        LINK
            mmltk::backend::models::rfdetr::training
            mmltk::backend::ml::cuda
            mmltk::frameworks::process
            mmltk_test_support)

    set(sources
        ${tests}/optimization/stock_training_parity.test.cpp
        ${tests}/distributed/distributed_placement.test.cpp
        ${tests}/optimization/training_supervision.test.cpp)
    set(ordinary_sources
        ${tests}/compiled_target_dma.test.cpp
        ${tests}/checkpoint/weight_artifact_resolution.test.cpp)
    if(BUILD_RFDETR_PYTHON_CHECKPOINT_LOADER)
        list(APPEND sources
            ${tests}/checkpoint/checkpoint.test.cpp)
        list(APPEND ordinary_sources
            ${tests}/checkpoint/checkpoint_parity.test.cpp
            ${tests}/optimization/upstream_optimizer_parity.test.cpp)
    endif()
    mmltk_add_catch_suite(mmltk_backend_models_rfdetr_training_tests "backend::models::rfdetr::training::")
    mmltk_register_headers(mmltk_backend_models_rfdetr_training_tests PRIVATE
        ${tests}/profile/train_profile_options.h
        ${tests}/session_fixture.h)
    mmltk_register_module_consumers(
        mmltk_backend_models_rfdetr_training_tests ${sources})
    mmltk_register_ordinary_sources(
        mmltk_backend_models_rfdetr_training_tests
        ${ordinary_sources}
        ${tests}/distributed/training_gradient_fixture.cpp
        ${tests}/distributed/training_gradient_reducer.test.cpp
        ${tests}/distributed/distributed_training.test.cpp
        ${tests}/distributed/distributed_dma.test.cpp
        ${tests}/distributed/distributed_launch.cpp
        ${tests}/execution_policy.test.cpp
        ${tests}/training_batch_balance.test.cpp
        ${tests}/optimization/training_quality.test.cpp
        ${tests}/evaluation_runtime.test.cpp
        ${tests}/telemetry_writer.test.cpp
        ${tests}/checkpoint/training_continuation.test.cpp
        ${tests}/checkpoint/training_snapshot.test.cpp
        ${tests}/checkpoint/model_merging.test.cpp)
    target_link_options(mmltk_backend_models_rfdetr_training_tests PRIVATE
        "LINKER:--wrap=cudaMemcpyAsync")
    target_include_directories(
        mmltk_backend_models_rfdetr_training_tests PRIVATE
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}
        ${tests})
    target_link_libraries(
        mmltk_backend_models_rfdetr_training_tests PRIVATE
        mmltk_backend_models_rfdetr_augmentation_test_support
        mmltk_backend_models_rfdetr_class_artifact_test_support
        mmltk_backend_models_rfdetr_encoder_training_test_support
        mmltk_backend_models_rfdetr_model_config_fixture
        mmltk_backend_models_rfdetr_training_fixture
        mmltk_entrypoints_cli_test_support
        mmltk::common::concurrency
        mmltk::common::io
        mmltk::backend::models::rfdetr::export
        mmltk_backend_ml_torch_test_support
        mmltk::backend::ml::torch_archive_cbor
        mmltk::backend::models::rfdetr::augmentation
        mmltk::backend::models::rfdetr::contract
        mmltk::backend::models::rfdetr::training
        mmltk::backend::ml::torch_dependencies
        mmltk::common::system
        mmltk::frameworks::process
        mmltk::frameworks::gpu
        nlohmann_json
        CUDA::cuda_driver
        mmltk_backend_data_test_support
        CUDA::cudart)
    if(BUILD_RFDETR_PYTHON_CHECKPOINT_LOADER)
        target_link_libraries(
            mmltk_backend_models_rfdetr_training_tests PRIVATE
            mmltk_backend_models_rfdetr_checkpoint_test_support
            mmltk_backend_models_rfdetr_optimizer_test_support)
    endif()
    mmltk_link_declarations(mmltk_backend_models_rfdetr_training_tests PRIVATE
        mmltk_backend_models_rfdetr_distributed_training_fixture)
    target_compile_definitions(
        mmltk_backend_models_rfdetr_training_tests PRIVATE
        MMLTK_RFDETR_PYTHON_CHECKPOINT_LOADER=$<IF:$<BOOL:${BUILD_RFDETR_PYTHON_CHECKPOINT_LOADER}>,1,0>)
    mmltk_target_cuda_architectures(
        mmltk_backend_models_rfdetr_training_tests)
    mmltk_enable_native_runtime_rpath(
        mmltk_backend_models_rfdetr_training_tests)
    mmltk_target_precompiled_headers(mmltk_backend_models_rfdetr_training_tests std linux json)

    mmltk_add_excluded_executable(mmltk_rfdetr_distributed_training_worker)
    mmltk_register_ordinary_sources(mmltk_rfdetr_distributed_training_worker
        ${tests}/distributed/distributed_training_worker.cpp
        ${tests}/distributed/distributed_dma_worker.cpp
        ${tests}/distributed/distributed_launch.cpp
        ${tests}/distributed/training_gradient_fixture.cpp)
    target_compile_definitions(mmltk_rfdetr_distributed_training_worker PRIVATE MMLTK_DISTRIBUTED_TRAINING_WORKER="/proc/self/exe")
    target_include_directories(mmltk_rfdetr_distributed_training_worker SYSTEM PRIVATE "${MMLTK_NVIDIA_native_ROOT}/include")
    target_link_libraries(mmltk_rfdetr_distributed_training_worker PRIVATE
        mmltk::backend::ml::torch_archive_cbor
        mmltk::common::concurrency
        mmltk::controller::direct_services
        "${MMLTK_NVIDIA_native_ROOT}/lib/libnccl.so"
        mmltk::frameworks::process
        mmltk::frameworks::reflection
        mmltk::common::system
        CUDA::cuda_driver
        mmltk::frameworks::gpu
        CUDA::cudart
        nlohmann_json
        mmltk_backend_data_test_support
        mmltk_backend_models_rfdetr_model_config_fixture
        mmltk::backend::models::rfdetr::training
        mmltk::backend::ml::cuda
        mmltk::backend::ml::torch_dependencies)
    mmltk_link_declarations(mmltk_rfdetr_distributed_training_worker PRIVATE
        mmltk_backend_models_rfdetr_distributed_training_fixture
        mmltk_backend_models_rfdetr_training_fixture)
    mmltk_target_cuda_architectures(mmltk_rfdetr_distributed_training_worker)
    mmltk_enable_native_runtime_rpath(mmltk_rfdetr_distributed_training_worker)
    add_dependencies(mmltk_backend_models_rfdetr_training_tests mmltk_rfdetr_distributed_training_worker)
    target_compile_definitions(mmltk_backend_models_rfdetr_training_tests PRIVATE
        MMLTK_TEST_SOURCE_ROOT="${CMAKE_SOURCE_DIR}"
        MMLTK_DISTRIBUTED_TRAINING_WORKER="$<TARGET_FILE:mmltk_rfdetr_distributed_training_worker>")

    mmltk_add_excluded_executable(mmltk_rfdetr_train_profile_runner)
    mmltk_register_module_consumers(
        mmltk_rfdetr_train_profile_runner
        ${tests}/profile/rfdetr_train_profile_runner.cpp)
    mmltk_register_headers(mmltk_rfdetr_train_profile_runner PRIVATE
        ${tests}/profile/train_profile_options.h)
    mmltk_link_declarations(mmltk_rfdetr_train_profile_runner PRIVATE
        mmltk::frameworks::reflection mmltk::backend::models::rfdetr::contract)
    target_link_libraries(mmltk_rfdetr_train_profile_runner PRIVATE
        mmltk::backend::data
        mmltk::backend::models::rfdetr::training
        mmltk::common::logging
        mmltk::common::system
        mmltk::backend::ml::torch_dependencies
        mmltk_backend_data_test_support
        mmltk_test_support)
    mmltk_register_header_isolation(mmltk_rfdetr_train_profile_runner)
    mmltk_target_cuda_architectures(mmltk_rfdetr_train_profile_runner)
    mmltk_enable_native_runtime_rpath(mmltk_rfdetr_train_profile_runner)
endfunction()
