include(MmltkComponent)
add_library(mmltk_backend_media_declarations INTERFACE)
add_library(mmltk::backend::media::declarations ALIAS mmltk_backend_media_declarations)
mmltk_register_public_headers(mmltk_backend_media_declarations
    BASE_DIRS ${CMAKE_SOURCE_DIR} FILES
        capture/capture_transport.h capture/capture_selection.h capture/source_rate.h live/live_display_settings.h
        live/live_capture_geometry.h live/live_frame_id.h live/live_candidate_facts.h live/live_collection_state.h
        live/live_sample_settings.h live/live_sample_policy_json.h live/live_detection_policy.h)
target_link_libraries(mmltk_backend_media_declarations INTERFACE mmltk::frameworks::reflection nlohmann_json)
mmltk_link_declarations(mmltk_backend_media_declarations INTERFACE
    mmltk::backend::imaging::primitives mmltk::backend::data::catalog
    mmltk::backend::ml::runtime mmltk::frameworks::gpu)
mmltk_register_header_isolation(mmltk_backend_media_declarations)
