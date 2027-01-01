include(MmltkComponent)

find_package(ZLIB REQUIRED)

mmltk_add_static_component(mmltk::frameworks::transport)

mmltk_register_headers(mmltk_frameworks_transport PUBLIC
        browser_record_ring.h
        browser_server.h)
mmltk_register_ordinary_sources(
    mmltk_frameworks_transport
    browser_record_ring.cpp
    browser_server.cpp)
target_sources(mmltk_frameworks_transport PRIVATE
    ${CMAKE_SOURCE_DIR}/third_party/uSockets/src/bsd.c
    ${CMAKE_SOURCE_DIR}/third_party/uSockets/src/context.c
    ${CMAKE_SOURCE_DIR}/third_party/uSockets/src/eventing/epoll_kqueue.c
    ${CMAKE_SOURCE_DIR}/third_party/uSockets/src/loop.c
    ${CMAKE_SOURCE_DIR}/third_party/uSockets/src/socket.c
    ${CMAKE_SOURCE_DIR}/third_party/uSockets/src/udp.c)
mmltk_register_headers(mmltk_frameworks_transport PRIVATE
    browser_server_lifecycle.h)

target_include_directories(mmltk_frameworks_transport SYSTEM PRIVATE
    ${CMAKE_SOURCE_DIR}/third_party/uWebSockets/src
    ${CMAKE_SOURCE_DIR}/third_party/uSockets/src
)
target_compile_definitions(mmltk_frameworks_transport PRIVATE
    _GNU_SOURCE
    LIBUS_NO_SSL
    LIBUS_USE_EPOLL
)

target_link_libraries(mmltk_frameworks_transport
    PUBLIC
        mmltk::common::concurrency
        mmltk::common::io
        mmltk::common::logging
        mmltk::common::types
        mmltk::frameworks::serialization
    PRIVATE
        ZLIB::ZLIB
)

## Build the server and output-ring tests together so both exercise the production transport.
function(mmltk_add_frameworks_transport_tests)
    set(tests "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests")
    mmltk_add_test_support(mmltk_frameworks_transport_test_support)
    mmltk_register_headers(mmltk_frameworks_transport_test_support PUBLIC ${tests}/support/browser_assets.h)
    mmltk_register_ordinary_sources(mmltk_frameworks_transport_test_support
        ${tests}/support/browser_assets.cpp)
    target_link_libraries(mmltk_frameworks_transport_test_support PUBLIC mmltk_test_support)
    mmltk_add_catch_suite(mmltk_frameworks_transport_tests "frameworks::transport::")
    mmltk_register_module_consumers(
        mmltk_frameworks_transport_tests
        ${tests}/browser_server.test.cpp
        ${tests}/browser_record_ring.test.cpp
    )
    target_include_directories(mmltk_frameworks_transport_tests
        SYSTEM PRIVATE
            ${CMAKE_SOURCE_DIR}/third_party/uSockets/src
    )
    target_link_libraries(mmltk_frameworks_transport_tests PRIVATE
        mmltk_frameworks_transport_test_support
        mmltk_test_support
        mmltk::frameworks::transport
    )
endfunction()
