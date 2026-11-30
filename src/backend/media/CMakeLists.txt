include(MmltkComponent)
add_library(mmltk_backend_media_declarations INTERFACE)
add_library(mmltk::backend::media::declarations ALIAS mmltk_backend_media_declarations)
mmltk_register_public_headers(mmltk_backend_media_declarations
    BASE_DIRS ${CMAKE_SOURCE_DIR} FILES capture/source_rate.h live/live_display_settings.h)
target_link_libraries(mmltk_backend_media_declarations INTERFACE mmltk::frameworks::reflection)
mmltk_register_header_isolation(mmltk_backend_media_declarations)
