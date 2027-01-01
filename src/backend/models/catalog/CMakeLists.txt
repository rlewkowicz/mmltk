include(MmltkComponent)

mmltk_add_static_component(mmltk::backend::models::catalog)

mmltk_register_headers(mmltk_backend_models_catalog PUBLIC
        artifacts.h
        model_descriptor.h
        model_registry.h)
mmltk_register_ordinary_sources(
    mmltk_backend_models_catalog
    model_registry.cpp
)
target_link_libraries(mmltk_backend_models_catalog
    PUBLIC
        mmltk::backend::models::contract
        mmltk::frameworks::reflection
    PRIVATE
        mmltk::backend::models::rfdetr::contract
)

## Registers catalog checks against the projected model and preset inventory.
function(mmltk_add_backend_models_catalog_tests)
    mmltk_add_catch_suite(mmltk_backend_models_catalog_tests "backend::models::catalog::")
    mmltk_register_module_consumers(
        mmltk_backend_models_catalog_tests
        ${CMAKE_SOURCE_DIR}/src/backend/models/catalog/tests/model_registry.test.cpp)
    target_link_libraries(mmltk_backend_models_catalog_tests PRIVATE
        mmltk_test_support
        mmltk::backend::models::catalog
    )
endfunction()
