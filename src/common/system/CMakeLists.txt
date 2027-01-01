include(MmltkComponent)

mmltk_add_static_component(mmltk::common::system)

mmltk_register_headers(mmltk_common_system PUBLIC
        dma_setup.h
        dma_storage.h
        cpu_affinity.h
        capture_worker_role.h
        capture_worker_placement.h
        capture_placement_protocol.h
        cpu_partition.h
        execution_policy.h
        numa_topology.h
        pcie_path.h
        numa_memory.h
        time_utils.h
        runtime_paths.h
)
mmltk_register_ordinary_sources(
    mmltk_common_system
    dma_setup.cpp
    dma_storage.cpp
    cpu_affinity.cpp
    cpu_partition.cpp
    capture_placement_protocol.cpp
    capture_worker_placement.cpp
    execution_policy.cpp
    numa_topology.cpp
    numa_memory.cpp
    runtime_paths.cpp
    time_utils.cpp)

target_link_libraries(mmltk_common_system
    PUBLIC
        mmltk::common::fd
        mmltk::common::types
        mmltk::frameworks::reflection
        Threads::Threads
        numa
        nlohmann_json
)

mmltk_register_header_isolation(mmltk_common_system)

mmltk_add_header_component(mmltk_common_system_test_support
    HEADERS tests/denied_syscall.h tests/numa_topology_test_support.h
    LINK mmltk::common::system)

## Register the execution policy and NUMA memory tests with shared system fixtures.
function(mmltk_add_common_system_tests)
    mmltk_add_catch_suite(mmltk_common_system_tests "common::system::")
    mmltk_register_ordinary_sources(mmltk_common_system_tests
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/execution_policy.test.cpp
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/numa_memory.test.cpp)
    target_link_libraries(mmltk_common_system_tests PRIVATE
        mmltk_common_system_test_support
        mmltk_test_support mmltk::common::system mmltk::common::concurrency)
endfunction()
