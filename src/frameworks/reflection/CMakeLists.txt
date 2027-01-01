include(MmltkComponent)

mmltk_add_static_component(mmltk::frameworks::reflection)

mmltk_register_headers(mmltk_frameworks_reflection PUBLIC
        cli_declarations.h
        cli_spelling.h
        declaration_annotations.h
        field_policy.h
        reflected_descriptors.h
        reflected_declarations.h
        reflected_field_policy.h
        record_projection.h
        reflection_metadata.h
        include/mmltk/frameworks/reflection/materializer.h
        include/mmltk/frameworks/reflection/member_path.h
        include/mmltk/frameworks/reflection/member_relation.h
)
target_include_directories(mmltk_frameworks_reflection PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
set_target_properties(mmltk_frameworks_reflection PROPERTIES
    LINKER_LANGUAGE CXX
)
target_link_libraries(mmltk_frameworks_reflection
    PUBLIC
        mmltk::common::types
)

mmltk_register_header_isolation(mmltk_frameworks_reflection)
