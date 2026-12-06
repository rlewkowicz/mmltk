include(MmltkComponent)
add_library(mmltk_backend_imaging_primitives INTERFACE)
add_library(mmltk::backend::imaging::primitives ALIAS mmltk_backend_imaging_primitives)
mmltk_register_public_headers(mmltk_backend_imaging_primitives
    BASE_DIRS ${CMAKE_SOURCE_DIR}
    FILES image_assist_settings.h mask_rle_text.h sampling.h raster/class_palette.h visual_geometry.h)
target_link_libraries(mmltk_backend_imaging_primitives INTERFACE mmltk_cxx26_dialect CUDA::cudart)
mmltk_link_declarations(mmltk_backend_imaging_primitives INTERFACE
    mmltk::frameworks::reflection)
mmltk_register_header_isolation(mmltk_backend_imaging_primitives)
add_subdirectory(resample)
