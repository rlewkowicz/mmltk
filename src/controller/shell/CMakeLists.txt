include(MmltkComponent)

mmltk_add_static_component(mmltk::controller::shell)

mmltk_register_headers(mmltk_controller_shell PUBLIC
        application_shell.h)
mmltk_register_headers(mmltk_controller_shell PRIVATE
    application_system_storage.h application_shutdown_order.h)
mmltk_register_ordinary_sources(
    mmltk_controller_shell
    application_shell.cpp
    application_system_storage.cpp
)
target_include_directories(mmltk_controller_shell PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
)
target_link_libraries(mmltk_controller_shell
    PUBLIC
        mmltk::common::system
        mmltk::controller::browser::direct
        mmltk::controller::contracts
        mmltk::controller::direct_services
        mmltk::frameworks::gpu
        mmltk::frameworks::reflection
        mmltk::frameworks::transport
    PRIVATE
        mmltk::controller::application_runtime
        mmltk::controller::application_systems_projection
        mmltk::controller::browser::protocol_v17
        mmltk::controller::visual_runtime
        mmltk::frameworks::serialization
)
mmltk_link_declarations(mmltk_controller_shell PUBLIC
    mmltk::controller::explore_system
    mmltk::controller::live_system
    mmltk::controller::visual_contract)
mmltk_register_header_isolation(mmltk_controller_shell)

## Register the shell suite covering lifecycle, dataset integration and Explore-to-upscale handoffs.
function(mmltk_add_controller_shell_tests)
    set(tests "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests")
    mmltk_add_catch_suite(mmltk_controller_shell_tests "controller::shell::")
    mmltk_register_ordinary_sources(
        mmltk_controller_shell_tests
        ${tests}/application_lifecycle_contract.test.cpp
        ${tests}/upscale_explore_wiring.test.cpp
        ${tests}/dataset_wiring.test.cpp
    )
    target_include_directories(mmltk_controller_shell_tests PRIVATE
        ${tests}
    )
    target_include_directories(mmltk_controller_shell_tests SYSTEM PRIVATE
        ${CMAKE_SOURCE_DIR}/third_party/uWebSockets/src
    )
    target_link_libraries(mmltk_controller_shell_tests PRIVATE
        mmltk_test_support
        mmltk::controller::application_systems_projection
        mmltk::controller::browser::protocol_v17
        mmltk::controller::contracts
        mmltk::controller::shell
        mmltk_frameworks_gpu_test_support
        mmltk::controller::direct_services
        nlohmann_json
        CUDA::cudart
    )
    mmltk_link_declarations(mmltk_controller_shell_tests PRIVATE
        mmltk_controller_services_test_support)
endfunction()
