include(MmltkComponent)

mmltk_add_static_component(mmltk::backend::models::rfdetr::contract)

mmltk_register_headers(mmltk_backend_models_rfdetr_contract PUBLIC
        augmentation_config.h
        class_layout.h
        deployment.h
        evaluation_metrics.h
        training_metrics.h
        training_artifacts.h
        training_document_limits.h
        training_request_json.h
        output_roles.h
        artifacts.h
        cli.h
        contract.h
        model_config.h
        model_topology.h
        encoder_pretraining.h
        preset_catalog.h
        learning_profile.h
        prediction_limits.h
        postprocess_selection.h
        precision.h
        execution_plan.h
        train_hyperparameters.h
        train_recipe.h
        training_supervision.h
        weight_catalog.h
        workflow_requests.h)
mmltk_register_headers(mmltk_backend_models_rfdetr_contract PRIVATE training_json_migration.h)
mmltk_register_ordinary_sources(
    mmltk_backend_models_rfdetr_contract
    deployment.cpp
    learning_profile.cpp
    model_config.cpp
    weight_catalog.cpp
    execution_plan.cpp
    training_artifacts.cpp
    training_metrics.cpp
    workflow_requests.cpp
)
target_link_libraries(mmltk_backend_models_rfdetr_contract
    PUBLIC
        mmltk::backend::models::contract
        mmltk::backend::data::catalog
        mmltk::frameworks::reflection
        nlohmann_json
    PRIVATE
        mmltk::frameworks::serialization
        mmltk::common::io
        mmltk::common::system
        mmltk::common::types
        mmltk::common::math
)

mmltk_link_declarations(mmltk_backend_models_rfdetr_contract PUBLIC
    mmltk::backend::data::loading_options
    mmltk::frameworks::gpu
    mmltk::frameworks::serialization
    mmltk::backend::imaging::resample)

mmltk_register_header_isolation(mmltk_backend_models_rfdetr_contract)

## Register the RF-DETR contract tests with the backend test graph.
function(mmltk_add_backend_models_rfdetr_contract_tests)
    set(tests "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests")
    set(sources
        ${tests}/training_supervision.test.cpp
        ${tests}/weight_catalog.test.cpp)
    if(BUILD_RFDETR_NATIVE)
        list(APPEND sources
            ${tests}/cli_aliases.test.cpp)
    endif()
    mmltk_add_catch_suite(mmltk_backend_models_rfdetr_contract_tests "backend::models::rfdetr::contract::")
    mmltk_register_module_consumers(
        mmltk_backend_models_rfdetr_contract_tests ${sources})
    target_link_libraries(
        mmltk_backend_models_rfdetr_contract_tests
        PRIVATE
            mmltk_test_support
            mmltk::backend::models::rfdetr::contract
            mmltk::frameworks::serialization
    )
    if(BUILD_RFDETR_NATIVE)
        mmltk_link_declarations(
            mmltk_backend_models_rfdetr_contract_tests PRIVATE
            mmltk::backend::models::rfdetr::inference)
        target_link_libraries(
            mmltk_backend_models_rfdetr_contract_tests PRIVATE
            mmltk_entrypoints_cli_test_support)
    endif()
endfunction()
