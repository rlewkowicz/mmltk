include(MmltkComponent)

mmltk_add_static_component(mmltk::controller::data_compute_systems)
mmltk_register_headers(mmltk_controller_data_compute_systems PUBLIC
        admitted_model_artifact.h
        compute_intent_materializer.h
        compute_runtime.h
        ../validate/validation_system.h
        ../validate/validation_types.h
        ../validate/validation_runtime.h
        ../export/export_system.h
        export_request.h
        prediction/predict_system.h
        prediction/prediction_run_output.h
        dataset_system.h
        model_system.h
        ../train/training_system.h)
mmltk_register_ordinary_sources(
    mmltk_controller_data_compute_systems
    prediction/detail/prediction_output.cpp
    detail/rendered_sample.cpp
    prediction/detail/prediction_sampling.cpp
    compute_intent_materializer.cpp
    compute_runtime.cpp
    ../export/export_run.cpp
    detail/cuda_runtime_resources.cpp
    dataset_system.cpp
    ../validate/validation_system.cpp
    ../validate/detail/validation_sample_output.cpp
    ../validate/detail/validation_samples.cpp)
mmltk_register_module_consumers(
    mmltk_controller_data_compute_systems
    ../export/export_system.cpp
    ../train/training_system.cpp
    model_system.cpp
    prediction/predict_system.cpp
    prediction/detail/prediction_preview.cpp)
mmltk_register_headers(mmltk_controller_data_compute_systems PRIVATE ../export/export_run.h
        detail/cuda_runtime_resources.h
        prediction/detail/prediction_output.h
        detail/rendered_sample.h
        prediction/detail/prediction_sampling.h
        prediction/detail/predict_revision.h
        prediction/detail/prediction_playback.h
        prediction/detail/prediction_preview.h
        ../validate/detail/validation_capture.h
        ../validate/detail/validation_sample_output.h
        ../validate/detail/validation_samples.h)
target_link_libraries(mmltk_controller_data_compute_systems
    PUBLIC
        mmltk::backend::models::rfdetr::contract
        mmltk::common::types
        mmltk::common::system
        mmltk::controller::application_boundary
        mmltk::controller::contracts
        mmltk::controller::runtime
        mmltk::controller::direct_services
        mmltk::controller::visual_contract
        mmltk::frameworks::gpu
        mmltk::frameworks::reflection
    PRIVATE
        mmltk::frameworks::serialization
        mmltk::backend::data
        mmltk::common::io
        mmltk::common::logging
        mmltk::common::concurrency
        mmltk::backend::models::rfdetr::inference
        mmltk::backend::models::rfdetr::training
        mmltk::controller::visual_runtime
        mmltk::backend::media::video
        mmltk::backend::imaging::raster
        mmltk::backend::imaging::resample
        mmltk::backend::imaging::explore
        mmltk::backend::ml::runtime
        mmltk::backend::models::rfdetr::export)
mmltk_link_declarations(mmltk_controller_data_compute_systems PUBLIC
    mmltk::backend::data
    mmltk::backend::imaging::raster
    mmltk::backend::models::rfdetr::training
    mmltk::controller::visual_runtime
    mmltk::backend::models::rfdetr::inference)
mmltk_register_header_isolation(mmltk_controller_data_compute_systems)

## Registers data and compute system tests with prediction playback and training fixtures.
function(mmltk_add_controller_subsystems_system_tests)
    set(tests "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests")
    find_package(Vulkan REQUIRED)
    mmltk_add_excluded_executable(mmltk_train_request_fixture)
    mmltk_register_ordinary_sources(mmltk_train_request_fixture
        ${tests}/train_request_fixture.cpp)
    target_link_libraries(mmltk_train_request_fixture PRIVATE
        mmltk::backend::models::rfdetr::contract mmltk::frameworks::serialization mmltk::frameworks::gpu)
    mmltk_add_catch_suite(mmltk_controller_data_compute_systems_tests "controller::data_compute_systems::")
    mmltk_register_ordinary_sources(
        mmltk_controller_data_compute_systems_tests
        ${tests}/application_data_compute_systems.test.cpp
        ${tests}/dataset_system.test.cpp
        ${tests}/model_system.test.cpp
        ${tests}/training_provider.test.cpp
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../validate/tests/validation_system.test.cpp
        ${tests}/application_compute_services.test.cpp
        ${tests}/prediction/prediction_output.test.cpp
        ${tests}/prediction/prediction_sampling.test.cpp
        ${tests}/prediction/prediction_playback.test.cpp
        ${tests}/prediction/prediction_test_support.cpp)
    mmltk_register_module_consumers(mmltk_controller_data_compute_systems_tests
        ${tests}/runtime_placement.test.cpp
        ${tests}/prediction/predict_system.test.cpp)
    mmltk_register_headers(mmltk_controller_data_compute_systems_tests PRIVATE
        ${tests}/prediction/prediction_test_support.h
        ${tests}/application_data_test_support.h)
    target_link_libraries(mmltk_controller_data_compute_systems_tests PRIVATE stb
        mmltk_backend_data_catalog_test_support
        mmltk_controller_services_test_support
        mmltk_backend_models_rfdetr_class_artifact_test_support
        mmltk_backend_ml_torch_test_support
        mmltk::backend::models::rfdetr::training
        mmltk_common_system_test_support
        mmltk_frameworks_gpu_test_support
        mmltk_test_support
        mmltk::backend::data
        mmltk::backend::models::rfdetr::contract
        mmltk::backend::models::rfdetr::inference
        mmltk::backend::media::video
        mmltk::common::io
        mmltk::controller::application_systems_projection
        mmltk::controller::browser::protocol_v17
        mmltk::controller::data_compute_systems
        mmltk::controller::runtime
        mmltk::controller::direct_services
        mmltk::controller::presentation_system
        mmltk_backend_data_test_support
        CUDA::cuda_driver
        mmltk_frameworks_gpu_hardware_test_support)
    mmltk_link_declarations(mmltk_controller_data_compute_systems_tests PRIVATE
        mmltk::backend::ml::runtime
        mmltk_backend_models_rfdetr_model_state_fixture)
    add_dependencies(mmltk_controller_data_compute_systems_tests mmltk_train_request_fixture)
    target_compile_definitions(mmltk_controller_data_compute_systems_tests PRIVATE
        MMLTK_TRAIN_REQUEST_FIXTURE="$<TARGET_FILE:mmltk_train_request_fixture>")
    mmltk_register_header_isolation(mmltk_controller_data_compute_systems_tests)
    mmltk_target_precompiled_headers(mmltk_controller_data_compute_systems_tests std linux json)
endfunction()
