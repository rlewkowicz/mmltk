include(MmltkComponent)
find_package(OpenSSL REQUIRED COMPONENTS Crypto)

mmltk_add_static_component(mmltk::common::fd)
mmltk_register_headers(mmltk_common_fd PUBLIC scoped_fd.h socket_message.h poll.h)
mmltk_register_ordinary_sources(mmltk_common_fd scoped_fd.cpp poll.cpp)

mmltk_add_static_component(mmltk::common::io)

mmltk_register_headers(mmltk_common_io PUBLIC
        checked_png.h
        event_fd.h
        file_digest.h
        file_memory.h
        json_file.h
        noexcept_io.h
        path_publication.h
        random_fill.h
        staging_directory.h
)
mmltk_register_ordinary_sources(
    mmltk_common_io
    checked_png.cpp
    file_digest.cpp
    file_memory.cpp
    event_fd.cpp
    noexcept_io.cpp
    random_fill.cpp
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
