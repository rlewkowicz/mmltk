include(MmltkComponent)

add_library(mmltk_controller_application_systems_projection INTERFACE)
add_library(mmltk::controller::application_systems_projection ALIAS
    mmltk_controller_application_systems_projection)
mmltk_register_headers(mmltk_controller_application_systems_projection PUBLIC application_systems.h)
target_link_libraries(mmltk_controller_application_systems_projection INTERFACE
    mmltk::controller::application_boundary
    mmltk::frameworks::reflection
    mmltk::frameworks::serialization)
mmltk_link_declarations(
    mmltk_controller_application_systems_projection INTERFACE
    mmltk::controller::contracts
    mmltk::controller::direct_services
    mmltk::controller::presentation_system)
if(BUILD_RFDETR_NATIVE)
    mmltk_link_declarations(
        mmltk_controller_application_systems_projection INTERFACE
        mmltk::controller::annotation_system
        mmltk::controller::data_compute_systems
        mmltk::controller::explore_system
        mmltk::controller::live_system
        mmltk::controller::upscale_system)
endif()
mmltk_register_header_isolation(mmltk_controller_application_systems_projection)

if(BUILD_RFDETR_NATIVE)
    add_library(mmltk_controller_application_runtime INTERFACE)
    add_library(mmltk::controller::application_runtime ALIAS
        mmltk_controller_application_runtime)
    target_link_libraries(mmltk_controller_application_runtime INTERFACE
        mmltk::controller::annotation_system
        mmltk::controller::data_compute_systems
        mmltk::controller::direct_services
        mmltk::controller::explore_system
        mmltk::controller::live_system
        mmltk::controller::presentation_system
        mmltk::controller::upscale_system)
endif()
