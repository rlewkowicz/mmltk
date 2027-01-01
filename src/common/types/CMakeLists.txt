include(MmltkComponent)

mmltk_add_static_component(mmltk::common::types)

mmltk_register_headers(mmltk_common_types PUBLIC
        workspace_buffer.h
        byte_encoding.h
        cancellation_observation.h
        container_shape.h
        container_utils.h
        cuda_qualifiers.h
        exception_message.h
        generation.h
        ordered_run.h
        stable_identity.h
        string_utils.h
        strong_id.h
        utf8.h
)
set_target_properties(mmltk_common_types PROPERTIES LINKER_LANGUAGE CXX)
mmltk_register_header_isolation(mmltk_common_types)
