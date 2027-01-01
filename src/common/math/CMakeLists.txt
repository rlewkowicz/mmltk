include(MmltkComponent)

mmltk_add_static_component(mmltk::common::math)

mmltk_register_headers(mmltk_common_math PUBLIC checked_arithmetic.h deterministic_sampling.h linear_assignment.h
)
mmltk_link_declarations(mmltk_common_math PUBLIC mmltk::common::types)
set_target_properties(mmltk_common_math PROPERTIES LINKER_LANGUAGE CXX)
mmltk_register_ordinary_sources(mmltk_common_math linear_assignment.cpp)
