include(MmltkComponent)
mmltk_add_static_component(mmltk::controller::runtime)
mmltk_register_headers(mmltk_controller_runtime PUBLIC local_run.h)
mmltk_register_ordinary_sources(mmltk_controller_runtime local_run.cpp)
target_link_libraries(mmltk_controller_runtime PUBLIC
    mmltk::common::system mmltk::controller::application_boundary)
mmltk_register_header_isolation(mmltk_controller_runtime)
