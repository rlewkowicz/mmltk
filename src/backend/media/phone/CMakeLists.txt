find_package(OpenSSL REQUIRED COMPONENTS SSL Crypto)
find_program(MMLTK_PHONE_CARGO cargo REQUIRED)
set(_manifest "${CMAKE_CURRENT_SOURCE_DIR}/Cargo.toml")
set(_workspace "${CMAKE_SOURCE_DIR}/src/frontend/iced")
set(_archive "${CMAKE_CURRENT_BINARY_DIR}/libmmltk_phone.a")
add_custom_command(OUTPUT "${_archive}"
    COMMAND "${MMLTK_PHONE_CARGO}" fetch --manifest-path "${_manifest}" --locked --target x86_64-unknown-linux-gnu
    COMMAND "${MMLTK_PHONE_CARGO}" build --manifest-path "${_manifest}" --release --locked --frozen
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different "$ENV{CARGO_TARGET_DIR}/release/libmmltk_phone.a" "${_archive}"
    DEPENDS src/lib.rs src/certificates.rs src/lan.rs src/https.rs src/phone.html Cargo.toml "${_workspace}/Cargo.lock" "${_workspace}/Cargo.toml"
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" VERBATIM)
add_custom_target(mmltk_phone_archive DEPENDS "${_archive}")
add_library(mmltk_phone STATIC IMPORTED GLOBAL)
set_target_properties(mmltk_phone PROPERTIES IMPORTED_LOCATION "${_archive}")
add_dependencies(mmltk_phone mmltk_phone_archive)
target_link_libraries(mmltk_phone INTERFACE OpenSSL::SSL OpenSSL::Crypto ${CMAKE_DL_LIBS})
