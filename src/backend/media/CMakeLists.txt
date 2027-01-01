include(MmltkComponent)
mmltk_add_header_component(mmltk::backend::media::declarations
    HEADERS
        capture/capture_transport.h
        capture/capture_selection.h
        capture/source_rate.h
        live/live_display_settings.h
        live/live_capture_geometry.h
        live/live_frame_id.h
        live/live_candidate_facts.h
        live/live_collection_state.h
        live/live_sample_budget.h
        live/live_sample_settings.h
        live/live_sample_provenance.h
        live/live_sample_policy_json.h
        live/live_detection_policy.h
    LINK
        mmltk::frameworks::reflection
        mmltk::frameworks::serialization
        mmltk::common::io
        nlohmann_json
    DECLARATIONS
        mmltk::backend::imaging::primitives
        mmltk::backend::data::catalog
        mmltk::backend::ml::runtime
        mmltk::frameworks::gpu)

if(BUILD_RFDETR_NATIVE)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(MMLTK_AVCODEC REQUIRED IMPORTED_TARGET GLOBAL libavcodec libavutil)
    mmltk_add_header_component(mmltk::backend::media::codec
        HEADERS codec_resources.h
        LINK mmltk_cxx26_dialect PkgConfig::MMLTK_AVCODEC)
endif()
