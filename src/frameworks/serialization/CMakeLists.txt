include(MmltkComponent)

mmltk_add_static_component(mmltk::frameworks::serialization)

mmltk_register_headers(mmltk_frameworks_serialization PUBLIC
        serialization.h
        json_scalar.h
        json_wire.h
        reflected_json.h
        cbor_field_annotations.h
        reflected_cbor.h
        reflected_cbor_detail.h
        cbor_wire.h)
mmltk_register_ordinary_sources(
    mmltk_frameworks_serialization
    cbor_wire.cpp
    json_wire.cpp
    reflected_cbor.cpp)
target_link_libraries(mmltk_frameworks_serialization
    PUBLIC
        mmltk::common::io
        mmltk::common::types
        mmltk::frameworks::reflection
        nlohmann_json
)

mmltk_register_header_isolation(mmltk_frameworks_serialization)

## Register the wire-format suite against the framework CBOR implementation.
function(mmltk_add_frameworks_serialization_tests)
    mmltk_add_catch_suite(mmltk_frameworks_serialization_tests "frameworks::serialization::")
    mmltk_register_headers(mmltk_frameworks_serialization_tests PRIVATE
        ${CMAKE_SOURCE_DIR}/src/frameworks/serialization/tests/reflected_cbor_test_types.h)
    mmltk_register_module_consumers(
        mmltk_frameworks_serialization_tests
        ${CMAKE_SOURCE_DIR}/src/frameworks/serialization/tests/cbor_wire.test.cpp)
    target_link_libraries(mmltk_frameworks_serialization_tests PRIVATE
        mmltk_test_support
        mmltk::frameworks::serialization
    )
endfunction()
