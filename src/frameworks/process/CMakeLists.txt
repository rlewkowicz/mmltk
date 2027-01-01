include(MmltkComponent)

mmltk_add_static_component(mmltk::frameworks::process)

mmltk_register_headers(mmltk_frameworks_process PUBLIC subprocess_utils.h
)
mmltk_register_ordinary_sources(mmltk_frameworks_process
    subprocess_utils.cpp)

target_link_libraries(mmltk_frameworks_process
    PUBLIC
        mmltk::common::io
        mmltk::common::system
        mmltk::common::types
    PRIVATE
        mmltk::common::concurrency
)

## Register the Catch suite for process supervision and file locking.
function(mmltk_add_frameworks_process_tests)
    mmltk_add_catch_suite(mmltk_frameworks_process_tests "frameworks::process::")
    mmltk_register_ordinary_sources(
        mmltk_frameworks_process_tests
        ${CMAKE_SOURCE_DIR}/src/frameworks/process/tests/subprocess_utils.test.cpp
    )
    target_link_libraries(mmltk_frameworks_process_tests PRIVATE
        mmltk_test_support
        mmltk::frameworks::process
    )
endfunction()
