include(MmltkComponent)

mmltk_add_static_component(mmltk::common::concurrency)

mmltk_register_headers(mmltk_common_concurrency PUBLIC
        event_cancellation.h
        parallel_range.h
        worker_pool.h
)
mmltk_register_ordinary_sources(
    mmltk_common_concurrency
    event_cancellation.cpp
    worker_pool.cpp)

target_link_libraries(mmltk_common_concurrency
    PUBLIC
        mmltk::common::io
        mmltk::common::math
        mmltk::common::system
        mmltk::common::types
        Threads::Threads
)

mmltk_register_header_isolation(mmltk_common_concurrency)

## Register the worker pool and cancellation observation tests in the common concurrency suite.
function(mmltk_add_common_concurrency_tests)
    mmltk_add_catch_suite(mmltk_common_concurrency_tests "common::concurrency::")
    mmltk_register_ordinary_sources(
        mmltk_common_concurrency_tests
        ${CMAKE_SOURCE_DIR}/src/common/concurrency/tests/worker_pool.test.cpp
        ${CMAKE_SOURCE_DIR}/src/common/concurrency/tests/cancellation_observation.test.cpp
    )
    target_link_libraries(mmltk_common_concurrency_tests
        PRIVATE
            mmltk_test_support
            mmltk_common_system_test_support
            mmltk::common::concurrency
            mmltk::common::system
    )
endfunction()
