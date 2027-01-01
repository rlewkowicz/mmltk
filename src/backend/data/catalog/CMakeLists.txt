include(MmltkComponent)
mmltk_add_static_component(mmltk::backend::data::catalog)
mmltk_register_headers(mmltk_backend_data_catalog PUBLIC class_catalog.h coco_catalog.h keypoint_schema.h keypoint_visibility.h)
mmltk_register_ordinary_sources(mmltk_backend_data_catalog class_catalog.cpp keypoint_schema.cpp)
target_link_libraries(mmltk_backend_data_catalog PUBLIC mmltk::frameworks::reflection)

mmltk_register_header_isolation(mmltk_backend_data_catalog)

mmltk_add_header_component(mmltk_backend_data_catalog_test_support
    HEADERS tests/keypoint_schema_fixture.h
    LINK mmltk::backend::data::catalog)
