include(MmltkComponent)
find_package(OpenSSL REQUIRED COMPONENTS Crypto)

add_library(mmltk_common_fd STATIC)
add_library(mmltk::common::fd ALIAS mmltk_common_fd)
mmltk_configure_component(mmltk_common_fd PUBLIC_DECLARATIONS)
mmltk_register_public_headers(mmltk_common_fd BASE_DIRS ${CMAKE_SOURCE_DIR} FILES scoped_fd.h socket_message.h)
mmltk_register_ordinary_sources(mmltk_common_fd scoped_fd.cpp)

add_library(mmltk_common_io STATIC)
add_library(mmltk::common::io ALIAS mmltk_common_io)
mmltk_configure_component(mmltk_common_io PUBLIC_DECLARATIONS)

mmltk_register_public_headers(mmltk_common_io
    BASE_DIRS ${CMAKE_SOURCE_DIR}
    FILES
        checked_png.h
        event_fd.h
        file_digest.h
        file_memory.h
        json_file.h
        noexcept_io.h
        path_publication.h
        poll.h
        staging_directory.h
)
mmltk_register_ordinary_sources(
    mmltk_common_io
    checked_png.cpp
    file_digest.cpp
    file_memory.cpp
    event_fd.cpp
    poll.cpp
    noexcept_io.cpp
    staging_directory.cpp
    json_file.cpp
    path_cleanup.cpp
    path_publication.cpp)

target_link_libraries(mmltk_common_io
    PUBLIC
        mmltk::common::fd
        mmltk::common::math
        mmltk::common::system
        mmltk::common::types
        nlohmann_json
    PRIVATE
        stb
        OpenSSL::Crypto
)
