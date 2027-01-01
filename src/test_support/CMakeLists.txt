include(MmltkComponent)
mmltk_add_test_support(mmltk_test_support)
mmltk_register_module_consumers(mmltk_test_support
    catch_main.cpp process/environment_test_utils.cpp filesystem_test_utils.cpp image_test_utils.cpp profile/profile_runner_common.cpp)
mmltk_register_ordinary_sources(mmltk_test_support gpu/cuda_test_gate.cpp gpu/cuda_test_gate.cu)
mmltk_register_headers(mmltk_test_support PUBLIC
    console_output.h
    async/async_test_assertions.hpp
    async/async_test_utils.hpp
    gpu/cuda_test_utils.hpp
    gpu/cuda_test_gate.h
    filesystem_test_utils.hpp
    image_test_utils.hpp
    process/environment_test_utils.hpp
    process/execution_policy_test_utils.hpp
    link_wrap.h
    process/linux_process_test_utils.hpp
    error_expectation_test_utils.hpp
    process/subprocess_test_utils.hpp
    profile/profile_runner_common.h
    profile/sample_quantiles.h
    utf8_test_data.h)
mmltk_link_declarations(mmltk_test_support PUBLIC mmltk::frameworks::reflection)
target_link_libraries(mmltk_test_support
    PUBLIC Catch2::Catch2 CUDA::cudart mmltk::common::io mmltk::common::logging mmltk::common::system stb
    PRIVATE mmltk::common::concurrency)
mmltk_register_header_isolation(mmltk_test_support)

mmltk_add_catch_suite(mmltk_test_support_tests "test-support::")
mmltk_register_ordinary_sources(mmltk_test_support_tests async/async_test_utils.test.cpp console_output.test.cpp)
target_link_libraries(mmltk_test_support_tests PRIVATE mmltk_test_support)
