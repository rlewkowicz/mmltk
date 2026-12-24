include(MmltkComponent)
find_package(PkgConfig REQUIRED)
pkg_check_modules(MMLTK_SCREEN_BUS REQUIRED IMPORTED_TARGET GLOBAL gio-unix-2.0)
pkg_check_modules(MMLTK_SCREEN_PW REQUIRED IMPORTED_TARGET GLOBAL libpipewire-0.3 libspa-0.2 libdrm)
pkg_check_modules(MMLTK_SCREEN_GBM REQUIRED IMPORTED_TARGET GLOBAL gbm)
pkg_check_modules(MMLTK_SCREEN_GL REQUIRED IMPORTED_TARGET GLOBAL egl gl libdrm)
# Keep imported system-header classification when header isolation projects the
# owner's usage requirements without linking back to the capture target.
foreach(_mmltk_screen_dependency IN ITEMS MMLTK_SCREEN_BUS MMLTK_SCREEN_PW MMLTK_SCREEN_GBM MMLTK_SCREEN_GL)
    set_property(TARGET PkgConfig::${_mmltk_screen_dependency} PROPERTY
        INTERFACE_SYSTEM_INCLUDE_DIRECTORIES
        "$<TARGET_PROPERTY:PkgConfig::${_mmltk_screen_dependency},INTERFACE_INCLUDE_DIRECTORIES>")
endforeach()

add_library(mmltk_backend_media_capture STATIC)
add_library(
    mmltk::backend::media::capture
    ALIAS mmltk_backend_media_capture
)
mmltk_configure_component(
    mmltk_backend_media_capture PUBLIC_DECLARATIONS)

mmltk_register_public_headers(mmltk_backend_media_capture
    BASE_DIRS ${CMAKE_SOURCE_DIR}
    FILES video_device_link.h video_device_inventory.h capture_types.h status.h live_video_source.h capture_session.h screen_capture_session.h)
mmltk_register_ordinary_sources(
    mmltk_backend_media_capture
    video_device_inventory.cpp
    capture_types.cpp
    capture_session_core.cpp
    usb_capture.c
    usb_video.cpp
    usb_vram_session.cpp
    usb_vram_frames.cu
    usb_rgb_writers.c
    capture_session_device.cpp
    capture_session_internal.cpp
)
mmltk_register_retained_module_importers(mmltk_backend_media_capture
    capture_session_usb.cpp usb_vram_session.cpp capture_session_preview.cpp screen_capture_session.cpp detail/pipewire_stream.cpp detail/screencast_portal.cpp)
mmltk_register_private_headers(mmltk_backend_media_capture
    detail/usb_control.h detail/usb_video.h detail/v4l2_formats.h
    detail/usb_vram_session.h detail/capture_frame_pages.h detail/capture_slot_pool.h detail/usb_capture.h detail/usb_rgb_writers.h detail/usb_pixel_upload.h detail/usb_frame_progress.h detail/usb_frame_storage.h
    detail/arrival_rate_limit.h detail/capture_session_impl.hpp detail/pipewire_support.h detail/pipewire_stream.h detail/screencast_portal.h)
target_include_directories(mmltk_backend_media_capture PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
)
target_link_libraries(mmltk_backend_media_capture
    PUBLIC mmltk::backend::media::declarations mmltk::frameworks::gpu
    PRIVATE
    mmltk::backend::data
    mmltk::backend::imaging::raster
    PkgConfig::MMLTK_SCREEN_BUS PkgConfig::MMLTK_SCREEN_PW
    CUDA::cudart CUDA::cuda_driver
    Threads::Threads
    mmltk::common::concurrency
    mmltk::common::io
    mmltk::common::logging
    nlohmann_json
    mmltk::common::system
    mmltk::common::types
)

mmltk_target_cuda_architectures(mmltk_backend_media_capture)
mmltk_register_header_isolation(mmltk_backend_media_capture)

add_library(mmltk_screen_capture_fixture STATIC EXCLUDE_FROM_ALL)
mmltk_configure_component(mmltk_screen_capture_fixture PUBLIC_DECLARATIONS)
mmltk_register_public_headers(mmltk_screen_capture_fixture
    BASE_DIRS ${CMAKE_SOURCE_DIR} FILES tests/support/screen_capture_fixture.h tests/support/live_review_pattern.h)
mmltk_register_private_headers(mmltk_screen_capture_fixture
    ../screen_egl.h tests/support/screen_producer.h tests/support/screen_producer_gpu.h)
mmltk_register_ordinary_sources(mmltk_screen_capture_fixture
    tests/support/screen_capture_fixture.cpp tests/support/screen_producer.cpp tests/support/screen_producer_gpu.cpp)
target_link_libraries(mmltk_screen_capture_fixture PUBLIC mmltk::backend::media::declarations PRIVATE
    mmltk::common::io PkgConfig::MMLTK_SCREEN_BUS PkgConfig::MMLTK_SCREEN_PW
    PkgConfig::MMLTK_SCREEN_GBM PkgConfig::MMLTK_SCREEN_GL Threads::Threads)
mmltk_link_declarations(mmltk_screen_capture_fixture PRIVATE mmltk::backend::media::capture)
mmltk_register_header_isolation(mmltk_screen_capture_fixture)
