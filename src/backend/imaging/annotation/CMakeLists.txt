include(MmltkComponent)

mmltk_add_static_component(mmltk::backend::imaging::annotation)

mmltk_register_retained_module_providers(mmltk_backend_imaging_annotation
    semantic_scene.cppm
    common.cppm
    core.cppm)
mmltk_register_module_consumers(
    mmltk_backend_imaging_annotation
    core.cpp
    core_persistence.cpp
    core_preview.cpp
    types.cpp
)
mmltk_register_ordinary_sources(
    mmltk_backend_imaging_annotation manual_mask_mapping.cpp manual_mask_mapping_cuda.cu)
mmltk_register_headers(mmltk_backend_imaging_annotation PUBLIC manual_mask_mapping.h detail/manual_mask_mapping_abi.h)
mmltk_register_headers(mmltk_backend_imaging_annotation PRIVATE
    detail/manual_mask_mapping_cuda_abi.h)
target_include_directories(mmltk_backend_imaging_annotation PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
)
target_link_libraries(mmltk_backend_imaging_annotation
    PRIVATE
        mmltk::backend::data::catalog
        mmltk::backend::imaging::primitives
        CUDA::cudart
        mmltk::common::io
        mmltk::frameworks::serialization
        nlohmann_json
        stb
)
mmltk_link_declarations(mmltk_backend_imaging_annotation PRIVATE mmltk::frameworks::gpu)
set_target_properties(mmltk_backend_imaging_annotation PROPERTIES
    CUDA_ARCHITECTURES "${CMAKE_CUDA_ARCHITECTURES}"
)

## Register the annotation Catch suite with core module consumers and catalog support.
function(mmltk_add_backend_imaging_annotation_tests)
    mmltk_add_catch_suite(mmltk_backend_imaging_annotation_tests "backend::imaging::annotation::")
    mmltk_register_module_consumers(
        mmltk_backend_imaging_annotation_tests
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/annotation_core.test.cpp
    )
    target_link_libraries(mmltk_backend_imaging_annotation_tests PRIVATE
        mmltk_test_support
        mmltk::backend::imaging::annotation
        mmltk::backend::data::catalog
    )
endfunction()

mmltk_register_header_isolation(mmltk_backend_imaging_annotation)
