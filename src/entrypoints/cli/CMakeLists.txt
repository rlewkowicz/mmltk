include(MmltkComponent)

add_executable(mmltk_entrypoints_cli)
add_executable(mmltk::entrypoints::cli ALIAS mmltk_entrypoints_cli)
mmltk_configure_component(mmltk_entrypoints_cli PRIVATE_DECLARATIONS)
mmltk_register_retained_module_importers(
    mmltk_entrypoints_cli cli.cpp)
mmltk_register_private_headers(
    mmltk_entrypoints_cli cli_output.h cli_options.h compile_layout_options.h cli_signal_scope.h
    ../source_transfer_options.h)
target_include_directories(mmltk_entrypoints_cli PRIVATE
    ${CMAKE_SOURCE_DIR}/third_party/spdmon/include
)
target_link_libraries(mmltk_entrypoints_cli PRIVATE
    mmltk::backend::data
    mmltk::backend::imaging::explore
    mmltk::common::logging
    mmltk::common::system
    mmltk::controller::contracts
    mmltk::controller::direct_services
    mmltk::frameworks::gpu
    mmltk::frameworks::reflection
    CUDA::cudart
)
if(BUILD_RFDETR_NATIVE)
    mmltk_register_private_headers(
        mmltk_entrypoints_cli rfdetr_cli_options.h)
    mmltk_register_retained_module_importers(
        mmltk_entrypoints_cli rfdetr_cli.cpp)
    target_compile_definitions(mmltk_entrypoints_cli PRIVATE
        MMLTK_BUILD_RFDETR_NATIVE=1
    )
    target_link_libraries(mmltk_entrypoints_cli PRIVATE
        mmltk::backend::models::rfdetr::contract
        mmltk::backend::models::rfdetr::augmentation
        mmltk::backend::models::rfdetr::core
        mmltk::backend::models::rfdetr::export
        mmltk::backend::models::rfdetr::inference
        mmltk::backend::models::rfdetr::training
    )
else()
    target_compile_definitions(mmltk_entrypoints_cli PRIVATE
        MMLTK_BUILD_RFDETR_NATIVE=0
    )
endif()

mmltk_enable_native_runtime_rpath(mmltk_entrypoints_cli)
set_target_properties(mmltk_entrypoints_cli PROPERTIES OUTPUT_NAME "mmltk")
install(TARGETS mmltk_entrypoints_cli
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)

add_library(mmltk_entrypoints_cli_test_support STATIC EXCLUDE_FROM_ALL)
mmltk_configure_component(
    mmltk_entrypoints_cli_test_support PUBLIC_DECLARATIONS)
mmltk_register_ordinary_sources(
    mmltk_entrypoints_cli_test_support tests/support/cli_path.cpp)
mmltk_register_public_headers(mmltk_entrypoints_cli_test_support
    BASE_DIRS ${CMAKE_SOURCE_DIR}
    FILES tests/support/cli_path.h)
target_compile_definitions(mmltk_entrypoints_cli_test_support PRIVATE
    MMLTK_TEST_MMLTK_CLI_PATH="$<TARGET_FILE:mmltk_entrypoints_cli>")
target_link_libraries(mmltk_entrypoints_cli_test_support PRIVATE mmltk::common::system)
add_dependencies(mmltk_entrypoints_cli_test_support mmltk_entrypoints_cli)
mmltk_register_header_isolation(mmltk_entrypoints_cli_test_support)

function(mmltk_add_entrypoints_cli_tests)
    add_executable(mmltk_entrypoints_cli_tests EXCLUDE_FROM_ALL)
    if(BUILD_RFDETR_NATIVE)
        target_compile_definitions(mmltk_entrypoints_cli_tests PRIVATE MMLTK_TEST_TORCH_RGB_RESIZE=1)
        target_link_libraries(mmltk_entrypoints_cli_tests PRIVATE
            mmltk::backend::models::rfdetr::contract
            mmltk_backend_models_rfdetr_encoder_training_test_support)
    endif()
    mmltk_register_retained_module_importers(
        mmltk_entrypoints_cli_tests
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/cli_runtime.test.cpp
    )
    mmltk_configure_component(
        mmltk_entrypoints_cli_tests PRIVATE_DECLARATIONS)
    target_link_libraries(mmltk_entrypoints_cli_tests PRIVATE
        mmltk_test_support
        mmltk_entrypoints_cli_test_support
        mmltk_backend_data_test_support
        mmltk_backend_imaging_explore_test_support
        mmltk::frameworks::reflection
    )
    catch_discover_tests(
        mmltk_entrypoints_cli_tests
        TEST_PREFIX "entrypoints::cli::"
        DISCOVERY_MODE PRE_TEST
        ADD_TAGS_AS_LABELS
    )
endfunction()

mmltk_register_ordinary_sources(mmltk_entrypoints_cli tool_launch.cpp)
mmltk_register_private_headers(mmltk_entrypoints_cli tool_launch.h)
mmltk_register_header_isolation(mmltk_entrypoints_cli)
