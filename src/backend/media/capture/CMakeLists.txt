include(MmltkComponent)
find_package(PkgConfig REQUIRED)
pkg_check_modules(MMLTK_SCREEN_BUS REQUIRED IMPORTED_TARGET GLOBAL gio-unix-2.0)
pkg_check_modules(MMLTK_SCREEN_PW REQUIRED IMPORTED_TARGET GLOBAL libpipewire-0.3 libspa-0.2 libdrm)
pkg_check_modules(MMLTK_SCREEN_GBM REQUIRED IMPORTED_TARGET GLOBAL gbm)

add_library(mmltk_backend_media_capture STATIC)
add_library(
    mmltk::backend::media::capture
    ALIAS mmltk_backend_media_capture
)
mmltk_configure_component(
    mmltk_backend_media_capture PUBLIC_DECLARATIONS)

mmltk_register_public_headers(mmltk_backend_media_capture
    BASE_DIRS ${CMAKE_SOURCE_DIR}
    FILES capture_types.h status.h live_video_source.h capture_session.h screen_capture_session.h)
mmltk_register_ordinary_sources(
    mmltk_backend_media_capture
    screen_capture_session.cpp
    detail/pipewire_stream.cpp
    capture_types.cpp
    capture_session_core.cpp
    capture_session_device.cpp
    capture_session_internal.cpp
    capture_session_preview.cpp
)
mmltk_register_retained_module_importers(mmltk_backend_media_capture detail/screencast_portal.cpp)
mmltk_register_private_headers(mmltk_backend_media_capture
    detail/capture_session_impl.hpp detail/pipewire_stream.h detail/screencast_portal.h)
target_include_directories(mmltk_backend_media_capture PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
)
target_link_libraries(mmltk_backend_media_capture
    PUBLIC mmltk::frameworks::gpu
    PRIVATE
    PkgConfig::MMLTK_SCREEN_BUS PkgConfig::MMLTK_SCREEN_PW
    CUDA::cudart
    Threads::Threads
    mmltk::common::concurrency
    mmltk::common::io
    mmltk::common::logging
    mmltk::common::system
    mmltk::common::types
)

mmltk_register_header_isolation(mmltk_backend_media_capture)

add_library(mmltk_screen_capture_fixture STATIC EXCLUDE_FROM_ALL)
mmltk_configure_component(mmltk_screen_capture_fixture PUBLIC_DECLARATIONS)
mmltk_register_public_headers(mmltk_screen_capture_fixture
    BASE_DIRS ${CMAKE_SOURCE_DIR} FILES tests/support/screen_capture_fixture.h)
mmltk_register_private_headers(mmltk_screen_capture_fixture tests/support/screen_producer.h)
mmltk_register_ordinary_sources(mmltk_screen_capture_fixture
    tests/support/screen_capture_fixture.cpp tests/support/screen_producer.cpp)
target_link_libraries(mmltk_screen_capture_fixture PRIVATE
    mmltk::common::io PkgConfig::MMLTK_SCREEN_BUS PkgConfig::MMLTK_SCREEN_PW
    PkgConfig::MMLTK_SCREEN_GBM Threads::Threads)
mmltk_register_header_isolation(mmltk_screen_capture_fixture)
