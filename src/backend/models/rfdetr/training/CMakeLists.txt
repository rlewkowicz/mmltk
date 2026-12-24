include(MmltkComponent)

set(MMLTK_INSTALL_PYTHONDIR
    "${CMAKE_INSTALL_DATADIR}/mmltk/python" CACHE STRING
    "Install-relative directory for Python bridge scripts")
if(BUILD_RFDETR_PYTHON_CHECKPOINT_LOADER)
    install(FILES "${MMLTK_RFDETR_PYTHON_CHECKPOINT_BRIDGE_SOURCE}"
        DESTINATION "${MMLTK_INSTALL_PYTHONDIR}"
        RENAME "rfdetr_checkpoint_bridge.py")
endif()

add_library(mmltk_backend_models_rfdetr_training STATIC)
add_library(
    mmltk::backend::models::rfdetr::training
    ALIAS mmltk_backend_models_rfdetr_training
)
mmltk_configure_component(
    mmltk_backend_models_rfdetr_training PUBLIC_DECLARATIONS)

mmltk_register_public_headers(
    mmltk_backend_models_rfdetr_training
    BASE_DIRS ${CMAKE_SOURCE_DIR}
    FILES
        training_partition.h
        train.h
        training_observation.h
        telemetry_writer.h
        checkpoint.h)
mmltk_register_private_headers(mmltk_backend_models_rfdetr_training detail/evaluation_runtime.h)
mmltk_register_retained_module_importers(
    mmltk_backend_models_rfdetr_training
    checkpoint.cpp
    checkpoint_io.cpp
    evaluation_run_owner.cpp
    evaluation_runtime.cpp
    gpu_augment.cpp
    target_builder.cpp
    train.cpp
    training_lanes.cpp
    training_model.cpp
    training_snapshot.cpp)
mmltk_register_ordinary_sources(
    mmltk_backend_models_rfdetr_training
    compiled_target_dma.cu
    training_card_exchange.cpp
    training_normalization.cpp
    training_batch_balance.cpp
    training_distributed.cpp
    training_session_checkpoint.cpp
    training_artifact.cpp
    training_checkpoint_inspection.cpp
    model_merging.cpp
    training_gradient_reducer.cpp
    training_data_plan.cpp
    training_schedule.cpp
    native_optimizer.cpp
    training_partition.cpp
    training_metrics.cpp
    training_ops.cpp
    training_continuation.cpp
    model_ema.cpp
    telemetry_writer.cpp)
mmltk_register_private_headers(
    mmltk_backend_models_rfdetr_training
    detail/training_card_exchange.h
    detail/training_collective.h
    detail/training_publication_timing.h
    detail/training_normalization.h
    detail/training_normalization_state.h
    detail/training_batch_balance.h
    detail/training_distributed.h
    detail/training_model.h
    detail/model_merging.h
    detail/training_session_checkpoint.h
    detail/training_identity_v1.h
    detail/training_artifact.h
    detail/training_gradient_reducer.h
    detail/training_data_plan.h
    detail/training_data_state.h
    detail/training_schedule.h
    detail/training_epoch_policy.h
    detail/compiled_target_dma.h
    detail/target_builder_private.h
    detail/gpu_augment_private.h
    detail/native_optimizer_private.h
    detail/training_scalar_packet.h
    detail/training_ops_private.h
    detail/training_continuation.h
    detail/model_ema.h
    detail/checkpoint_private.h
    detail/training_step.h
    detail/training_lanes.h
    detail/training_snapshot.h
    detail/training_metric_state.h
    detail/training_metrics.h)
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
        mmltk::frameworks::serialization
        CUDA::cudart
        nlohmann_json
)
set_target_properties(mmltk_backend_models_rfdetr_training PROPERTIES
    CUDA_ARCHITECTURES "${CMAKE_CUDA_ARCHITECTURES}"
    CUDA_RESOLVE_DEVICE_SYMBOLS ON
    CUDA_SEPARABLE_COMPILATION ON)
mmltk_enable_torch(mmltk_backend_models_rfdetr_training PRIVATE)

mmltk_target_precompiled_headers(mmltk_backend_models_rfdetr_training std linux torch)

function(mmltk_add_backend_models_rfdetr_encoder_training_test_support)
    add_library(mmltk_backend_models_rfdetr_encoder_training_test_support INTERFACE)
    mmltk_register_public_headers(
        mmltk_backend_models_rfdetr_encoder_training_test_support
        BASE_DIRS ${CMAKE_SOURCE_DIR}
        FILES ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/encoder_training_fixture.h)
    target_link_libraries(
        mmltk_backend_models_rfdetr_encoder_training_test_support INTERFACE
        mmltk::backend::models::rfdetr::contract
        mmltk_backend_data_test_support
        mmltk::common::io
        mmltk::frameworks::reflection
        Catch2::Catch2)
    mmltk_register_header_isolation(
        mmltk_backend_models_rfdetr_encoder_training_test_support)
endfunction()

function(mmltk_add_backend_models_rfdetr_optimizer_test_support)
    add_library(mmltk_backend_models_rfdetr_optimizer_test_support INTERFACE)
    mmltk_register_public_headers(
        mmltk_backend_models_rfdetr_optimizer_test_support
        BASE_DIRS ${CMAKE_SOURCE_DIR}
        FILES ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/optimizer_fixture.h)
    target_link_libraries(mmltk_backend_models_rfdetr_optimizer_test_support INTERFACE
        mmltk::backend::models::rfdetr::training
        mmltk::backend::models::rfdetr::core
        mmltk::backend::ml::cuda)
    mmltk_register_header_isolation(mmltk_backend_models_rfdetr_optimizer_test_support)
endfunction()

function(mmltk_add_backend_models_rfdetr_training_tests)
    set(sources
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/stock_training_parity.test.cpp
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/distributed_placement.test.cpp
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/training_supervision.test.cpp)
    set(ordinary_sources
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/compiled_target_dma.test.cpp
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/weight_artifact_resolution.test.cpp)
    if(BUILD_RFDETR_PYTHON_CHECKPOINT_LOADER)
        list(APPEND sources
            ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/checkpoint.test.cpp)
        list(APPEND ordinary_sources
            ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/checkpoint_parity.test.cpp
            ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/upstream_optimizer_parity.test.cpp)
    endif()
    add_executable(mmltk_backend_models_rfdetr_training_tests
        EXCLUDE_FROM_ALL)
    mmltk_configure_component(
        mmltk_backend_models_rfdetr_training_tests PRIVATE_DECLARATIONS)
    mmltk_register_private_headers(
        mmltk_backend_models_rfdetr_training_tests
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/session_fixture.h
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/distributed_launch.h
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/model_state_fixture.h
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/training_continuation_fixture.h
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/training_gradient_fixture.h)
    mmltk_register_retained_module_importers(
        mmltk_backend_models_rfdetr_training_tests ${sources})
    mmltk_register_ordinary_sources(
        mmltk_backend_models_rfdetr_training_tests
        ${ordinary_sources}
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/training_gradient_fixture.cpp
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/training_gradient_reducer.test.cpp
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/distributed_training.test.cpp
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/distributed_dma.test.cpp
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/distributed_launch.cpp
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/execution_policy.test.cpp
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/training_batch_balance.test.cpp
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/training_quality.test.cpp
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/evaluation_runtime.test.cpp
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/telemetry_writer.test.cpp
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/training_continuation.test.cpp
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/training_snapshot.test.cpp
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/model_merging.test.cpp)
    target_link_options(mmltk_backend_models_rfdetr_training_tests PRIVATE
        "LINKER:--wrap=cudaMemcpyAsync")
    target_include_directories(
        mmltk_backend_models_rfdetr_training_tests PRIVATE
        ${CMAKE_SOURCE_DIR}

        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests)
    target_link_libraries(
        mmltk_backend_models_rfdetr_training_tests PRIVATE
        mmltk_backend_models_rfdetr_augmentation_test_support
        mmltk_backend_models_rfdetr_class_artifact_test_support
        mmltk_backend_models_rfdetr_encoder_training_test_support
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
    target_compile_definitions(
        mmltk_backend_models_rfdetr_training_tests PRIVATE
        MMLTK_RFDETR_PYTHON_CHECKPOINT_LOADER=$<IF:$<BOOL:${BUILD_RFDETR_PYTHON_CHECKPOINT_LOADER}>,1,0>)
    mmltk_target_cuda_architectures(
        mmltk_backend_models_rfdetr_training_tests)
    mmltk_enable_native_runtime_rpath(
        mmltk_backend_models_rfdetr_training_tests)
    catch_discover_tests(mmltk_backend_models_rfdetr_training_tests
        TEST_PREFIX "backend::models::rfdetr::training::"
        DISCOVERY_MODE PRE_TEST ADD_TAGS_AS_LABELS)

    add_executable(mmltk_rfdetr_distributed_training_worker EXCLUDE_FROM_ALL)
    mmltk_configure_component(mmltk_rfdetr_distributed_training_worker PRIVATE_DECLARATIONS)
    mmltk_register_ordinary_sources(mmltk_rfdetr_distributed_training_worker
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/distributed_training_worker.cpp
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/distributed_dma_worker.cpp
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/distributed_launch.cpp
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/training_gradient_fixture.cpp)
    mmltk_register_private_headers(mmltk_rfdetr_distributed_training_worker
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/training_gradient_fixture.h
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/training_continuation_fixture.h
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/distributed_launch.h)
    target_compile_definitions(mmltk_rfdetr_distributed_training_worker PRIVATE MMLTK_DISTRIBUTED_TRAINING_WORKER="/proc/self/exe")
    target_include_directories(mmltk_rfdetr_distributed_training_worker PRIVATE ${CMAKE_SOURCE_DIR})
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
        mmltk::backend::models::rfdetr::training
        mmltk::backend::ml::cuda
        mmltk::backend::ml::torch_dependencies)
    mmltk_target_cuda_architectures(mmltk_rfdetr_distributed_training_worker)
    mmltk_enable_native_runtime_rpath(mmltk_rfdetr_distributed_training_worker)
    add_dependencies(mmltk_backend_models_rfdetr_training_tests mmltk_rfdetr_distributed_training_worker)
    target_compile_definitions(mmltk_backend_models_rfdetr_training_tests PRIVATE
        MMLTK_TEST_SOURCE_ROOT="${CMAKE_SOURCE_DIR}"
        MMLTK_DISTRIBUTED_TRAINING_WORKER="$<TARGET_FILE:mmltk_rfdetr_distributed_training_worker>")

    add_executable(mmltk_rfdetr_train_profile_runner EXCLUDE_FROM_ALL)
    mmltk_configure_component(
        mmltk_rfdetr_train_profile_runner PRIVATE_DECLARATIONS)
    mmltk_register_retained_module_importers(
        mmltk_rfdetr_train_profile_runner
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/rfdetr_train_profile_runner.cpp)
    target_include_directories(mmltk_rfdetr_train_profile_runner PRIVATE
        ${CMAKE_SOURCE_DIR}
)
    target_link_libraries(mmltk_rfdetr_train_profile_runner PRIVATE
        mmltk::backend::data
        mmltk::backend::models::rfdetr::training
        mmltk::common::logging
        mmltk::common::system
        mmltk::backend::ml::torch_dependencies
        mmltk_backend_data_test_support
        mmltk_test_support)
    mmltk_target_cuda_architectures(mmltk_rfdetr_train_profile_runner)
    mmltk_enable_native_runtime_rpath(mmltk_rfdetr_train_profile_runner)
endfunction()
