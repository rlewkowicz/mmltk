include(MmltkComponent)

mmltk_add_static_component(mmltk::backend::imaging::raster)

mmltk_register_retained_module_providers(
    mmltk_backend_imaging_raster raster.cppm)
mmltk_register_module_consumers(
    mmltk_backend_imaging_raster raster.cpp)
mmltk_register_ordinary_sources(
    mmltk_backend_imaging_raster
    masks/compact_mask_read.cpp
    images/training_sample_image.cpp
    images/training_sample_image.cu
    caption/caption_raster.cpp
    images/rendered_image_writer.cpp
    caption/caption_raster.cu
    assist/image_assist.cpp
    assist/image_assist.cu
    images/image_operations.cpp
    images/image_operations.cu
    images/chw_image.cu
    raster_cuda.cu
    masks/mask_pack_cuda.cu)
mmltk_register_headers(mmltk_backend_imaging_raster PUBLIC training_sample_image.h caption/native_caption_metrics.h rendered_image_writer.h caption/caption_raster.h image_assist.h chw_image.h image_operations.h image_containment.h)
mmltk_register_headers(mmltk_backend_imaging_raster PRIVATE
    caption/caption_raster_cuda.h
    masks/compact_mask_read.h
    masks/mask_pack_cuda_abi.h
    detail/raster_math.cuh
    assist/assist_image_views.h
    images/training_sample_image_cuda.h
    assist/image_assist_cuda.h
    images/image_operations_cuda.h
    detail/raster_cuda_abi.h
)
target_include_directories(mmltk_backend_imaging_raster PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_BINARY_DIR}
)
mmltk_link_declarations(mmltk_backend_imaging_raster PUBLIC mmltk::backend::data::sample_geometry)
target_link_libraries(mmltk_backend_imaging_raster
    PUBLIC
        mmltk::backend::data::catalog
        mmltk::frameworks::gpu
        CUDA::cudart
        mmltk::backend::imaging::primitives
    PRIVATE
        mmltk::backend::imaging::resample
        mmltk::common::io
        mmltk::common::system
        stb
        mmltk::common::concurrency
        mmltk::common::math
        mmltk::common::types
        CUDA::cuda_driver
        CUDA::nppif
        CUDA::nppim
)
set_target_properties(mmltk_backend_imaging_raster PROPERTIES
    CUDA_ARCHITECTURES "${CMAKE_CUDA_ARCHITECTURES}"
)

mmltk_register_headers(mmltk_backend_imaging_raster PUBLIC skeleton_projection.h mask_logits.h)
mmltk_register_header_isolation(mmltk_backend_imaging_raster)

## Register the raster test suite and its image-processing dependencies.
function(mmltk_add_backend_imaging_raster_tests)
    set(tests "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests")
    mmltk_add_catch_suite(mmltk_backend_imaging_raster_tests "backend::imaging::raster::")
    mmltk_register_ordinary_sources(mmltk_backend_imaging_raster_tests
        ${tests}/caption_raster.test.cpp
        ${tests}/rendered_image_writer.test.cpp
        ${tests}/image_assist.test.cpp)
    mmltk_register_module_consumers(mmltk_backend_imaging_raster_tests
        ${tests}/image_operations.test.cpp
        ${tests}/validation_overlay.test.cpp)
    target_link_libraries(mmltk_backend_imaging_raster_tests PRIVATE
        mmltk::backend::data stb mmltk_test_support mmltk_frameworks_gpu_test_support mmltk::backend::imaging::raster)
    mmltk_enable_native_runtime_rpath(mmltk_backend_imaging_raster_tests)
endfunction()

# Only the existing bundled font is admitted; runtime has no font-path lookup.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/src/frontend/iced/assets/SourceSansPro-Regular.otf")
file(READ "${CMAKE_SOURCE_DIR}/src/frontend/iced/assets/SourceSansPro-Regular.otf" MMLTK_CAPTION_FONT_HEX HEX)
string(REGEX REPLACE "(..)" "0x\\1," MMLTK_CAPTION_FONT_BYTES "${MMLTK_CAPTION_FONT_HEX}")
file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/caption_font_data.h" CONTENT "static constexpr unsigned char kCaptionFont[] = {${MMLTK_CAPTION_FONT_BYTES}};\n" @ONLY)

# The face is embedded in native code; its notices must accompany native installs.
install(FILES "${CMAKE_SOURCE_DIR}/src/frontend/iced/assets/OFL.txt"
    DESTINATION share/licenses/mmltk/caption-font)
install(FILES "${CMAKE_SOURCE_DIR}/third_party/stb/stb_truetype.h"
    DESTINATION share/licenses/mmltk/stb-truetype)
