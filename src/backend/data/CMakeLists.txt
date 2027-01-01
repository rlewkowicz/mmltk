include(MmltkComponent)

find_package(simdjson 3.13.0 EXACT CONFIG REQUIRED GLOBAL
    PATHS /opt/simdjson/lib/cmake/simdjson
    NO_DEFAULT_PATH)
# Make the imported target's default system classification available to the
# header-isolation projection of the owner's compile requirements as well.
set_property(TARGET simdjson::simdjson APPEND PROPERTY
    INTERFACE_SYSTEM_INCLUDE_DIRECTORIES
    "$<TARGET_PROPERTY:simdjson::simdjson,INTERFACE_INCLUDE_DIRECTORIES>")
find_package(Arrow 25.0.1 EXACT CONFIG REQUIRED GLOBAL
    PATHS /opt/arrow/lib/cmake/Arrow NO_DEFAULT_PATH)
find_package(Parquet 25.0.1 EXACT CONFIG REQUIRED GLOBAL
    PATHS /opt/arrow/lib/cmake/Parquet NO_DEFAULT_PATH)
install(DIRECTORY /opt/arrow/share/licenses/arrow/
    DESTINATION share/mmltk/licenses/arrow)
find_package(CURL REQUIRED)
find_package(LibArchive REQUIRED GLOBAL)

find_path(MMLTK_TURBOJPEG_INCLUDE_DIR
    NAMES turbojpeg.h
    HINTS /usr/include /usr/local/include)
find_library(MMLTK_TURBOJPEG_LIBRARY
    NAMES turbojpeg
    HINTS
        /usr/lib/x86_64-linux-gnu
        /usr/local/lib
        /usr/local/lib64
        /usr/lib64
        /usr/lib)
if(NOT MMLTK_TURBOJPEG_INCLUDE_DIR OR NOT MMLTK_TURBOJPEG_LIBRARY)
    message(FATAL_ERROR
        "backend.data requires libjpeg-turbo headers and library")
endif()
include(CheckSymbolExists)
set(CMAKE_REQUIRED_INCLUDES "${MMLTK_TURBOJPEG_INCLUDE_DIR}")
set(CMAKE_REQUIRED_LIBRARIES "${MMLTK_TURBOJPEG_LIBRARY}")
check_symbol_exists(
    tjDecompressHeader3 "turbojpeg.h"
    MMLTK_HAVE_TURBOJPEG_DECOMPRESS_HEADER3)
check_symbol_exists(
    tjDecompress2 "turbojpeg.h"
    MMLTK_HAVE_TURBOJPEG_DECOMPRESS2)
unset(CMAKE_REQUIRED_INCLUDES)
unset(CMAKE_REQUIRED_LIBRARIES)
if(NOT MMLTK_HAVE_TURBOJPEG_DECOMPRESS_HEADER3 OR
   NOT MMLTK_HAVE_TURBOJPEG_DECOMPRESS2)
    message(FATAL_ERROR
        "backend.data requires the TurboJPEG 2.x decompression API")
endif()

mmltk_add_header_component(mmltk::backend::data::loading_options
    HEADERS loading/data_loading_options.h
    LINK mmltk_cxx26_dialect
    DECLARATIONS mmltk::frameworks::reflection)

mmltk_add_header_component(mmltk::backend::data::sample_geometry
    HEADERS mask_run.h sample_geometry.h
    LINK mmltk_cxx26_dialect
    DECLARATIONS
        mmltk::backend::data::catalog
        mmltk::backend::imaging::primitives
        mmltk::backend::imaging::resample)

mmltk_add_static_component(mmltk::backend::data)

mmltk_register_headers(mmltk_backend_data PUBLIC
        directory_writer.h
        image_decoder.h
        compile_trace_selection.h
        benchmark/benchmark_dataset_compiler.h
        benchmark/benchmark_dataset_options.h
        compiled/compiled_image_stream.h
        compiled/compiled_image_geometry.h
        compiled/compiled_dataset.h
        compiled/compiled_tensor_format.h
        compiled/compiled_object_manifest.h
        compiled/compiled_payload.h
        compiled/compiled_block_target.h
        compiled/compiled_migration.h
        compiled/compiled_projection.h
        compiler/compile_output_options.h
        loading/compiled_route.h
        loading/compiled_slice.h
        loading/compiled_slice_integrity.h
        loading/compiled_source_reader.h
        loading/compiled_transfer.h
        compiled/compiled_file_layout.h
        compiled_file.h
        compiled/compiled_format.h
        compiled/compiled_format_limits.h
        compiler/dataset_compile_phase.h
        compiler/dataset_compile_progress.h
        compiler/dataset_compiler.h
        compiler/execution/detail/compile_execution_observer.h
        compiler/directory_assets.h
        loading/dataset_index_schedule.h
        loading/dataset_loader.h
        compiled/compiled_file_utils.h
)
mmltk_register_ordinary_sources(mmltk_backend_data
    directory_writer.cpp
    sample_geometry.cpp
    compiler/execution/compile_workspace.cpp
    image_decoder.cpp
    compiler/execution/compile_pixel_workspace.cpp
    compiler/execution/compile_execution.cpp
    compiler/execution/compile_resources.cpp
    storage/file_work_queue.cpp
    compiled/compiled_file_layout.cpp
    compiled/images/compiled_image_geometry.cpp
    compiled/compiled_dataset.cpp
    compiled/compiled_tensor_format.cpp
    compiled/publication/compiled_object_manifest.cpp
    compiled/publication/compiled_block_target.cpp
    compiled/compiled_migration.cpp
    compiled/images/compiled_projection.cpp
    compiled/publication/compiled_publication.cpp
    compiled/publication/tensor_integrity.cu
    loading/compiled_source_reader.cpp
    loading/file_dma_reader.cpp
    benchmark/annotations/benchmark_json.cpp
    benchmark/annotations/benchmark_annotations.cpp
    benchmark/annotations/benchmark_annotation_parsers.cpp
    benchmark/coconut/coconut_import.cpp
    benchmark/coconut/coconut_staging.cpp
    benchmark/coconut/annotations/coconut_annotation_identity.cpp
    benchmark/coconut/annotations/coconut_annotations.cpp
    benchmark/coconut/coconut_input.cpp
    benchmark/coconut/inventory/coconut_inventory.cpp
    benchmark/coconut/coconut_native_image.cpp
    benchmark/coconut/inventory/coconut_physical.cpp
    benchmark/coconut/annotations/coconut_mask_recovery.cpp
    benchmark/coconut/coconut_parquet.cpp
    benchmark/coconut/coconut_catalog.cpp
    benchmark/annotations/benchmark_annotation_cache.cpp
    benchmark/acquisition/benchmark_cache.cpp
    benchmark/pipeline/benchmark_trace.cpp
    benchmark/benchmark_catalog.cpp
    benchmark/pipeline/benchmark_compiler.cpp
    benchmark/pipeline/benchmark_cancellation.cpp
    benchmark/benchmark_custom_recipe.cpp
    benchmark/coconut/coconut_recipe.cpp
    benchmark/pipeline/benchmark_pipeline.cpp
    benchmark/annotations/benchmark_labels.cpp
    benchmark/pipeline/benchmark_progress.cpp
    benchmark/acquisition/benchmark_staging.cpp
    benchmark/acquisition/benchmark_storage.cpp
    benchmark/acquisition/open_images_acquisition.cpp
    benchmark/acquisition/benchmark_curl.cpp
    benchmark/acquisition/benchmark_download.cpp
    benchmark/acquisition/benchmark_archive.cpp
    benchmark/images/benchmark_images.cpp
    benchmark/images/benchmark_image_publication.cpp
    benchmark/images/benchmark_image_input.cpp
    benchmark/images/benchmark_image_decoder.cpp
    benchmark/benchmark_sampling.cpp
    compiler/dataset_compiler_progress.cpp
    mask_rle_utils.cpp)
mmltk_register_module_consumers(mmltk_backend_data
    storage/compiled_slot_storage.cpp
    compiled/images/compiled_image_stream.cpp
    benchmark/pipeline/benchmark_writer.cpp
    compiler/dataset_compiler.cpp
    compiler/dataset_compiler_layout.cpp
    compiler/dataset_compiler_pixels.cpp
    compiler/dataset_compiler_scan_labels.cpp
    loading/dataset_loader.cpp)
mmltk_register_ordinary_sources(mmltk_backend_data
    storage/storage_reservation.cpp
    storage/staged_artifact.cpp)
set_source_files_properties(loading/file_dma_reader.cpp PROPERTIES
    SKIP_PRECOMPILE_HEADERS ON)
mmltk_register_headers(mmltk_backend_data PRIVATE
    loading/file_dma_reader.h
    storage/disk_ring.h
    detail/tensor_integrity.h
    detail/tensor_compilation.h
    detail/compiled_publication.h
    detail/projected_images.h
    benchmark/annotations/benchmark_annotation_cache.h
    benchmark/annotations/benchmark_json.h
    benchmark/annotations/benchmark_annotations.h
    benchmark/acquisition/detail/benchmark_archive.h
    benchmark/coconut/detail/coconut_parquet.h
    benchmark/coconut/detail/coconut_parquet_pool.h
    benchmark/coconut/detail/coconut_json.h
    benchmark/coconut/detail/coconut_import.h
    benchmark/coconut/detail/coconut_staging.h
    benchmark/coconut/annotations/coconut_annotation_identity.h
    benchmark/coconut/annotations/coconut_annotations.h
    benchmark/coconut/detail/coconut_input.h
    benchmark/coconut/inventory/coconut_inventory_io.h
    benchmark/coconut/detail/coconut_native_image.h
    benchmark/coconut/inventory/coconut_physical.h
    benchmark/coconut/annotations/coconut_mask_recovery.h
    benchmark/coconut/detail/coconut_catalog.h
    benchmark/coconut/inventory/coconut_inventory.h
    benchmark/acquisition/detail/benchmark_cache.h
    benchmark/pipeline/detail/benchmark_trace.h
    benchmark/detail/benchmark_catalog.h
    benchmark/pipeline/detail/benchmark_compiler.h
    benchmark/detail/benchmark_recipe.h
    benchmark/detail/benchmark_custom_recipe.h
    benchmark/coconut/detail/coconut_recipe.h
    benchmark/pipeline/detail/benchmark_progress.h
    benchmark/pipeline/detail/benchmark_cancellation.h
    compiler/execution/detail/compile_workspace.h
    compiler/execution/detail/compile_arena_observation.h
    compiler/execution/detail/compile_json_number.h
    compiler/execution/detail/compile_pixel_workspace.h
    compiler/execution/detail/compile_observation.h
    detail/compiled_label_workspace.h
    compiler/execution/detail/compile_progress_delivery.h
    compiler/execution/detail/compile_execution.h
    compiler/execution/detail/compile_resources.h
    compiler/execution/detail/compile_admission.h
    storage/file_work_queue.h
    benchmark/acquisition/detail/benchmark_staging.h
    benchmark/acquisition/detail/benchmark_storage.h
    benchmark/acquisition/detail/open_images_acquisition.h
    benchmark/acquisition/detail/benchmark_curl.h
    benchmark/acquisition/detail/benchmark_download.h
    benchmark/images/benchmark_image_facts.h
    benchmark/images/benchmark_images.h
    benchmark/images/benchmark_image_publication.h
    benchmark/images/benchmark_image_input.h
    benchmark/images/benchmark_image_decoder.h
    benchmark/detail/benchmark_sampling.h
    benchmark/pipeline/detail/benchmark_pipeline.h
    benchmark/annotations/benchmark_labels.h
    benchmark/pipeline/detail/benchmark_writer.h
    storage/worker_queue.h
    compiler/detail/dataset_compiler_internal.h
    compiler/detail/dataset_annotation_json.h
    detail/mask_rle_utils.h
    storage/storage_reservation.h
    storage/staged_artifact.h
    storage/compiled_slot_storage.h)

## Attach data, benchmark and compiler execution include directories using the caller's target
## visibility.
function(_mmltk_data_includes target visibility)
    target_include_directories(${target} ${visibility}
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/benchmark
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/compiler/execution/detail)
endfunction()

_mmltk_data_includes(mmltk_backend_data PRIVATE)
target_include_directories(mmltk_backend_data
    PRIVATE
        ${CMAKE_SOURCE_DIR}/platform/gpu-dma
        ${MMLTK_TURBOJPEG_INCLUDE_DIR}
)
target_include_directories(mmltk_backend_data SYSTEM PRIVATE
    ${CMAKE_SOURCE_DIR}/platform/gpu-dma/uapi
    ${CMAKE_SOURCE_DIR}/third_party/json/include
)
target_link_libraries(mmltk_backend_data
    PUBLIC
        nlohmann_json
        mmltk::backend::imaging::primitives
        mmltk::backend::imaging::resample
        mmltk::backend::data::catalog
        mmltk::backend::data::loading_options
        mmltk::backend::data::sample_geometry
        mmltk::common::io
        mmltk::common::math
        mmltk::common::system
        mmltk::frameworks::reflection
        mmltk::frameworks::gpu
        Threads::Threads
        CUDA::cudart
    PRIVATE
        mmltk::common::concurrency
        mmltk::common::logging
        mmltk::common::types
        mmltk::frameworks::process
        mmltk::frameworks::serialization
        CURL::libcurl
        LibArchive::LibArchive
        rapidgzip::rapidgzip
        simdjson::simdjson
        Arrow::arrow_static
        Parquet::parquet_static
        stb
        CUDA::cuda_driver
        ${MMLTK_TURBOJPEG_LIBRARY}
)

mmltk_register_header_isolation(mmltk_backend_data)

mmltk_target_precompiled_headers(mmltk_backend_data std linux json)

## Register the data test suites and shared dataset and benchmark fixture dependencies.
function(mmltk_add_backend_data_tests)
    set(tests "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests")
    find_package(ZLIB REQUIRED)
    mmltk_add_test_support(mmltk_backend_data_test_support)
    mmltk_register_ordinary_sources(mmltk_backend_data_test_support
        ${tests}/test_fixture.cpp)
    mmltk_register_headers(mmltk_backend_data_test_support PUBLIC
        ${tests}/test_fixture.h
        ${tests}/benchmark/benchmark_fixture.h
        ${tests}/benchmark/benchmark_http_fixture.h)
    mmltk_add_header_component(mmltk_backend_data_benchmark_fixtures
        HEADERS ${tests}/benchmark/benchmark_writer_fixture.h
        LINK mmltk::backend::data mmltk_test_support)
    _mmltk_data_includes(mmltk_backend_data_benchmark_fixtures INTERFACE)
    mmltk_link_declarations(mmltk_backend_data_test_support PRIVATE mmltk_backend_data_benchmark_fixtures)
    target_link_libraries(mmltk_backend_data_test_support PUBLIC
        mmltk_test_support
        mmltk::backend::data
        stb
        PRIVATE LibArchive::LibArchive Arrow::arrow_static Parquet::parquet_static
    )
    mmltk_register_header_isolation(mmltk_backend_data_test_support)

    mmltk_add_catch_suite(mmltk_backend_data_tests "backend::data::")
    if(BUILD_RFDETR_NATIVE)
        target_compile_definitions(mmltk_backend_data_tests PRIVATE MMLTK_TEST_TORCH_RGB_RESIZE=1)
        target_link_libraries(mmltk_backend_data_tests PRIVATE mmltk::backend::models::rfdetr::augmentation)
    endif()
    mmltk_register_module_consumers(mmltk_backend_data_tests
        ${tests}/compile_progress.test.cpp
        ${tests}/roundtrip.test.cpp
        ${tests}/benchmark/benchmark_dataset.test.cpp)
    mmltk_register_ordinary_sources(mmltk_backend_data_tests
        ${tests}/compiled_migration.test.cpp
        ${tests}/compiled_block_target.test.cpp
        ${tests}/file_dma_reader.test.cpp
        ${tests}/compiled_dma_consumers.test.cpp
        ${tests}/benchmark/coconut_dataset.test.cpp
        ${CMAKE_SOURCE_DIR}/src/backend/data/catalog/tests/class_catalog.test.cpp
        ${CMAKE_SOURCE_DIR}/src/backend/data/catalog/tests/keypoint_schema.test.cpp
        ${CMAKE_SOURCE_DIR}/src/common/io/tests/file_digest.test.cpp
        ${CMAKE_SOURCE_DIR}/src/common/io/tests/path_publication.test.cpp)
    target_include_directories(mmltk_backend_data_tests PRIVATE
        ${CMAKE_SOURCE_DIR}/platform/gpu-dma
        ${tests}
    )
    target_compile_definitions(mmltk_backend_data_tests PRIVATE
        MMLTK_TEST_SOURCE_ROOT="${CMAKE_SOURCE_DIR}"
    )
    mmltk_link_declarations(mmltk_backend_data_tests PRIVATE mmltk_backend_data_benchmark_fixtures)
    target_link_libraries(mmltk_backend_data_tests PRIVATE
        mmltk_backend_imaging_resample_test_support
        mmltk::backend::imaging::resample
        mmltk_test_support
        mmltk::backend::data
        mmltk::common::concurrency
        mmltk::common::io
        mmltk::common::logging
        mmltk::common::system
        mmltk::frameworks::gpu
        mmltk_backend_data_test_support
        mmltk_frameworks_gpu_test_support
        mmltk::frameworks::serialization
        CUDA::cudart
        CUDA::cuda_driver
        nlohmann_json
        simdjson::simdjson
        Arrow::arrow_static
        Parquet::parquet_static
        LibArchive::LibArchive
        ZLIB::ZLIB
        stb
    )
    target_link_options(mmltk_backend_data_tests PRIVATE "LINKER:--wrap=lstat")

    mmltk_add_excluded_executable(mmltk_backend_data_profile_runner)
    mmltk_register_module_consumers(
        mmltk_backend_data_profile_runner
        ${tests}/profile/profile_runner.cpp
        ${tests}/profile/profile_support.cpp)
    mmltk_register_ordinary_sources(mmltk_backend_data_profile_runner
        ${tests}/profile/profile_pipeline.cpp)
    mmltk_register_headers(mmltk_backend_data_profile_runner PRIVATE
        ${tests}/profile/profile_support.h)
    target_include_directories(mmltk_backend_data_profile_runner PRIVATE
        ${tests}
    )
    mmltk_link_declarations(mmltk_backend_data_profile_runner PRIVATE mmltk_backend_data_benchmark_fixtures)
    target_link_libraries(mmltk_backend_data_profile_runner PRIVATE
        mmltk::backend::data
        mmltk::common::logging
        mmltk::common::system
        mmltk::frameworks::gpu
        mmltk_backend_data_test_support
        CUDA::cudart
    )
    mmltk_register_header_isolation(mmltk_backend_data_profile_runner)
endfunction()
