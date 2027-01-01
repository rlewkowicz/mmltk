include(MmltkComponent)
mmltk_add_header_component(mmltk::backend::imaging::primitives
    HEADERS
        annotation_color.h
        annotation_shape.h
        color_conversion.h
        image_assist_settings.h
        mask_rle_text.h
        sampling.h
        raster/class_palette.h
        visual_geometry.h
    LINK mmltk_cxx26_dialect CUDA::cudart
    DECLARATIONS mmltk::common::types mmltk::frameworks::reflection)
add_subdirectory(resample)
