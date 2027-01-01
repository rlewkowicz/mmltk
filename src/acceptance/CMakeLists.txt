include(CheckCXXSourceRuns)
include(MmltkComponent)

## Enable native test suites and profiling runners, requiring clone3 and pollable process
## descriptors in the build environment.
option(BUILD_TESTS "Build tests and profile runners" OFF)
if(NOT BUILD_TESTS)
    return()
endif()

check_cxx_source_runs([=[
    #include <cstdint>
    #include <csignal>
    #include <linux/sched.h>
    #include <poll.h>
    #include <sys/syscall.h>
    #include <sys/wait.h>
    #include <unistd.h>

    int main() {
        int pidfd = -1;
        clone_args arguments{};
        arguments.flags = CLONE_PIDFD;
        arguments.pidfd = reinterpret_cast<std::uintptr_t>(&pidfd);
        arguments.exit_signal = SIGCHLD;
        const auto child = static_cast<pid_t>(
            ::syscall(SYS_clone3, &arguments, sizeof(arguments)));
        if (child == 0) ::_exit(0);
        if (child < 0 || pidfd < 0) return 1;
        pollfd ready{.fd = pidfd, .events = POLLIN, .revents = 0};
        const timespec timeout{.tv_sec = 1, .tv_nsec = 0};
        const int ready_count = ::ppoll(&ready, 1U, &timeout, nullptr);
        if (ready_count != 1 || (ready.revents & POLLIN) == 0) {
            static_cast<void>(
                ::syscall(SYS_pidfd_send_signal, pidfd, SIGKILL, nullptr, 0U));
            siginfo_t ignored{};
            static_cast<void>(::waitid(
                P_PIDFD, static_cast<id_t>(pidfd), &ignored, WEXITED));
            static_cast<void>(::close(pidfd));
            return 2;
        }
        siginfo_t terminal{};
        const int wait_result = ::waitid(
            P_PIDFD, static_cast<id_t>(pidfd), &terminal, WEXITED);
        static_cast<void>(::close(pidfd));
        return wait_result == 0 && terminal.si_pid == child &&
                       terminal.si_code == CLD_EXITED &&
                       terminal.si_status == 0
                   ? 0
                   : 3;
    }
]=] MMLTK_HAVE_ATOMIC_PIDFD_TEST_SUPPORT)
if(NOT MMLTK_HAVE_ATOMIC_PIDFD_TEST_SUPPORT)
    message(FATAL_ERROR
        "BUILD_TESTS requires Linux kernel 5.4 or newer with "
        "clone3(CLONE_PIDFD), pollable pidfds, and waitid(P_PIDFD); "
        "the build/test container seccomp profile must allow clone3.")
endif()

enable_testing()

# An opt-in hardware diagnostic with no product, Firefox, or Catch2 dependency.
find_package(Vulkan REQUIRED)
mmltk_add_excluded_executable(mmltk_cuda_vulkan_interop)
mmltk_register_ordinary_sources(
    mmltk_cuda_vulkan_interop
    diagnostics/cuda_vulkan_interop.cpp
    diagnostics/cuda_vulkan_fill.cu)
mmltk_register_headers(mmltk_cuda_vulkan_interop PRIVATE diagnostics/cuda_vulkan_fill.h)
mmltk_target_cuda_architectures(mmltk_cuda_vulkan_interop)
mmltk_link_declarations(mmltk_cuda_vulkan_interop PRIVATE mmltk::frameworks::gpu)
target_link_libraries(mmltk_cuda_vulkan_interop PRIVATE CUDA::cuda_driver CUDA::cudart Vulkan::Vulkan)

## Keep Catch2 manuals out of the application installation.
set(CATCH_INSTALL_DOCS OFF CACHE BOOL "Install Catch2 documentation" FORCE)
## Exclude Catch2 integration extras from the installed tree.
set(CATCH_INSTALL_EXTRAS OFF CACHE BOOL "Install Catch2 extras" FORCE)
## Disable development-only Catch2 targets in this build.
set(CATCH_DEVELOPMENT_BUILD OFF CACHE BOOL "Build Catch2 development extras" FORCE)
## Skip the framework's own test suite when building project tests.
set(CATCH_BUILD_TESTING OFF CACHE BOOL "Build Catch2 self tests" FORCE)
## Omit Catch2 sample programs from the build graph.
set(CATCH_BUILD_EXAMPLES OFF CACHE BOOL "Build Catch2 examples" FORCE)
## Leave the framework's supplementary tests disabled.
set(CATCH_BUILD_EXTRA_TESTS OFF CACHE BOOL "Build Catch2 extra tests" FORCE)
## Avoid building the benchmark programs shipped with Catch2.
set(CATCH_BUILD_BENCHMARKS OFF CACHE BOOL "Build Catch2 benchmarks" FORCE)
## Force Catch2's single-threaded assertion mode for this configuration.
set(CATCH_CONFIG_NO_THREAD_SAFE_ASSERTIONS ON CACHE BOOL
    "Force-disable Catch2 thread-safe assertions" FORCE)
file(MAKE_DIRECTORY
    "${CMAKE_BINARY_DIR}/third_party/catch2/generated-includes/catch2")
add_subdirectory(
    ${CMAKE_SOURCE_DIR}/third_party/catch2
    ${CMAKE_BINARY_DIR}/third_party/catch2
    EXCLUDE_FROM_ALL
)
set_target_properties(Catch2 Catch2WithMain PROPERTIES
    POSITION_INDEPENDENT_CODE ON
)
list(APPEND CMAKE_MODULE_PATH ${CMAKE_SOURCE_DIR}/third_party/catch2/extras)
include(Catch)

add_subdirectory("${CMAKE_SOURCE_DIR}/src/test_support"
    "${CMAKE_BINARY_DIR}/src/test_support")

mmltk_add_catch_suite(mmltk_acceptance "acceptance::")
add_executable(mmltk::acceptance ALIAS mmltk_acceptance)
mmltk_register_ordinary_sources(
    mmltk_acceptance tests/workspace_registration.test.cpp)
mmltk_register_module_consumers(
    mmltk_acceptance tests/reporter_logging.test.cpp)
target_include_directories(mmltk_acceptance PRIVATE
    ${CMAKE_SOURCE_DIR}/third_party/firefox
    ${CMAKE_SOURCE_DIR}/third_party/spdmon/include
)
target_compile_definitions(mmltk_acceptance PRIVATE
    MMLTK_TEST_MMLTK_GUI_LAUNCHER="/opt/mmltk/bin/mmltk-browser-host"
    MMLTK_TEST_SOURCE_ROOT="${CMAKE_SOURCE_DIR}"
)
target_link_libraries(mmltk_acceptance PRIVATE
    mmltk_test_support
    mmltk::common::logging
    mmltk::common::system
)
if(BUILD_RFDETR_NATIVE)
    mmltk_register_module_consumers(
        mmltk_acceptance
        tests/compiled_dataset_explore.test.cpp
    )
    mmltk_register_ordinary_sources(
        mmltk_acceptance
        tests/compile_progress_presentation.test.cpp)
    target_link_libraries(mmltk_acceptance PRIVATE
        mmltk::backend::data
        mmltk::backend::imaging::explore
        mmltk::common::io
        mmltk::controller::browser::direct
        mmltk::controller::contracts
        mmltk::controller::direct_services
        mmltk::controller::shell
        mmltk::controller::data_compute_systems
        mmltk_backend_models_rfdetr_augmentation_test_support
        mmltk_backend_data_test_support
        mmltk_backend_imaging_explore_test_support
        CUDA::cudart
        nlohmann_json
    )

    mmltk_add_excluded_executable(mmltk_workspace_wayland_integration)
    target_include_directories(mmltk_workspace_wayland_integration PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/tests/wayland)
    mmltk_register_module_consumers(mmltk_workspace_wayland_integration tests/workflow_wayland_inputs.cpp)
    mmltk_register_ordinary_sources(mmltk_workspace_wayland_integration
        tests/wayland/session.cpp
        tests/wayland/capture/studio_parity.cpp
        tests/wayland/audit_facts.cpp
        tests/wayland/capture/artifact_cursor.cpp
        tests/wayland/audits/surface_audit.cpp
        tests/wayland/performance/performance_audit.cpp tests/wayland/capture/screen_audit.cpp
        tests/wayland/capture/pixel_audit.cpp
        tests/wayland/audits/native_audit.cpp
        tests/wayland/audits/browser_audit.cpp
        tests/wayland/control_bounds.cpp
        tests/wayland/scenarios.cpp
        tests/wayland/capture/artifact_cursor.test.cpp
        tests/wayland/capture/studio_parity.test.cpp
        tests/wayland/performance/performance_audit.test.cpp
        tests/wayland/audits.test.cpp
        tests/wayland/audits/surface_audit.test.cpp
        tests/wayland/audits/browser_audit.test.cpp
    )
    mmltk_register_headers(mmltk_workspace_wayland_integration PRIVATE
        tests/workflow_wayland_inputs.h
        tests/wayland/session.h
        tests/wayland/capture/studio_parity.h
        tests/wayland/audit_replay.h
        tests/wayland/capture/artifact_cursor.h
        tests/wayland/audit_facts.h
        tests/wayland/audits/surface_audit.h
        tests/wayland/performance_workload.h
        tests/wayland/performance/performance_audit.h tests/wayland/capture/screen_audit.h
        tests/wayland/capture/pixel_audit.h
        tests/wayland/audits/native_audit.h
        tests/wayland/audits/browser_audit.h
        tests/wayland/control_bounds.h
    )
        target_compile_definitions(mmltk_workspace_wayland_integration PRIVATE
        MMLTK_TEST_MMLTK_GUI_LAUNCHER="/opt/mmltk/bin/mmltk-browser-host")
    target_link_libraries(mmltk_workspace_wayland_integration PRIVATE
        mmltk::backend::media::capture
        mmltk::backend::media::live
        mmltk::common::system
        mmltk::backend::imaging::resample
        mmltk_screen_capture_fixture
        mmltk_backend_models_rfdetr_encoder_training_test_support
        PkgConfig::MMLTK_AVFORMAT mmltk::backend::media::codec
        stb
        mmltk::backend::imaging::primitives
        mmltk_test_support
        mmltk::backend::data
        mmltk::common::io
        mmltk::controller::contracts
        mmltk::controller::direct_services
        mmltk::controller::upscale_system
        mmltk::controller::visual_contract
        mmltk::backend::models::rfdetr::core
        mmltk::backend::models::rfdetr::inference
        mmltk::backend::models::rfdetr::training
        mmltk::backend::models::rfdetr::export
        mmltk::backend::ml::torch_dependencies
        mmltk_backend_data_test_support
        CUDA::cuda_driver
        mmltk_backend_imaging_explore_test_support
        nlohmann_json)
    mmltk_link_declarations(mmltk_workspace_wayland_integration PRIVATE
        mmltk::backend::ml::runtime
        mmltk::backend::imaging::raster
        mmltk_backend_models_rfdetr_model_state_fixture
        mmltk::controller::browser::schema
        mmltk::controller::explore_system
        mmltk::controller::presentation_system
        mmltk::frameworks::serialization)
    mmltk_register_header_isolation(mmltk_workspace_wayland_integration)
    mmltk_target_precompiled_headers(mmltk_workspace_wayland_integration std linux json)
endif()

mmltk_add_common_system_tests()
mmltk_add_common_concurrency_tests()
mmltk_add_frameworks_gpu_tests()
mmltk_add_frameworks_process_tests()
mmltk_add_frameworks_serialization_tests()
mmltk_add_frameworks_transport_tests()
mmltk_add_backend_imaging_resample_tests()
mmltk_add_backend_data_tests()
if(BUILD_RFDETR_NATIVE)
    mmltk_add_backend_models_rfdetr_encoder_training_test_support()
    mmltk_add_backend_models_rfdetr_optimizer_test_support()
endif()
mmltk_add_backend_models_rfdetr_contract_tests()
mmltk_add_backend_models_catalog_tests()
mmltk_add_entrypoints_cli_tests()

if(BUILD_RFDETR_NATIVE)
    mmltk_add_backend_ml_cuda_tests()
    mmltk_add_backend_imaging_raster_tests()
    mmltk_add_backend_ml_layers_tests()
    mmltk_add_backend_imaging_annotation_tests()
    mmltk_add_backend_imaging_explore_tests()
    mmltk_add_backend_imaging_upscale_tests()
    mmltk_add_backend_media_live_tests()
    mmltk_add_controller_presentation_tests()
    mmltk_add_controller_annotation_tests()
    mmltk_add_controller_explore_tests()
    mmltk_add_controller_upscale_tests()
    mmltk_add_controller_live_tests()
    mmltk_add_backend_models_rfdetr_core_tests()
    mmltk_add_backend_models_rfdetr_augmentation_tests()
    mmltk_add_backend_models_rfdetr_training_tests()
    mmltk_add_backend_models_rfdetr_inference_tests()
    mmltk_add_backend_media_video_tests()
    mmltk_add_backend_models_rfdetr_export_tests()
    mmltk_add_entrypoints_tools_tests()
endif()

if(TARGET mmltk_controller_shell)
    mmltk_add_controller_shell_tests()
    mmltk_add_entrypoints_desktop_tests()
    mmltk_add_controller_firefox_process_tests()
    mmltk_add_controller_services_tests()
    mmltk_add_controller_browser_tests()
endif()
if(TARGET mmltk_controller_data_compute_systems)
    mmltk_add_controller_subsystems_system_tests()
endif()
