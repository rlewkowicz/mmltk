include(MmltkComponent)

add_library(mmltk_backend_media_live STATIC)
add_library(mmltk::backend::media::live ALIAS mmltk_backend_media_live)
mmltk_configure_component(mmltk_backend_media_live PUBLIC_DECLARATIONS)

mmltk_register_public_headers(mmltk_backend_media_live
    BASE_DIRS ${CMAKE_SOURCE_DIR}
    FILES live_sample_collector.h live_training_sample.h live_detection_completion.h live_held_renderer.h live_skeleton_drawing.h live_decision.h live_capture.h live_dispatch.h live_performance_window.h live_measurement.h analysis_duration.h live_analysis_measurement.h live_display_timing.h live_types.h live_analysis_product.h manual_overlay_document.h live_session_controller.h)
mmltk_register_ordinary_sources(
    mmltk_backend_media_live
    live_training_sample.cpp
    live_sample_collector.cpp
    live_detection_completion.cpp
    live_held_renderer.cpp
    live_detection_policy.cpp
    live_capture.cpp
    live_gpu_pipeline.cpp
    live_gpu_pipeline.cu
    live_display_timing.cpp
    live_tracker.cpp
    live_types.cpp
    live_analysis_product.cpp
    live_state_signal.cpp
    workspace_frame_signal.cpp
    manual_overlay_document.cpp
)
mmltk_register_retained_module_importers(mmltk_backend_media_live
    live_instance_drawing.cpp live_skeleton_drawing.cpp live_decision_worker.cpp live_device_types.cpp screen_frame_transfer.cpp live_analyzer_worker.cpp live_compositor.cpp live_manual_overlay_worker.cpp live_processing.cpp live_session_controller.cpp live_video_ingress.cpp live_raw_frame_cache.cpp live_measurement.cpp)
mmltk_register_private_headers(
    mmltk_backend_media_live
    ../screen_egl.h
    detail/live_instance_drawing.h
    detail/live_decision_worker.h
    detail/live_tracker.h
    detail/live_analyzer_worker.h
    detail/live_gpu_publication.h
    detail/live_gpu_pipeline.h
    detail/live_performance.h
    detail/analysis_frame.h
    detail/live_compositor_owner.h
    detail/live_device_types.h
    detail/live_raw_frame_cache.h
    detail/live_manual_overlay_worker.h
    detail/live_output_callback_lifetime.h
    detail/live_physical_retirement.h
    detail/live_state_signal.h
    detail/live_region.h
    detail/live_session_owner.h
    detail/live_slot_state.h
    detail/screen_frame_transfer.h
    detail/live_video_ingress.h
    detail/overlay_palette.h
    detail/workspace_frame_signal.h)
target_include_directories(mmltk_backend_media_live PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
mmltk_link_declarations(mmltk_backend_media_live PUBLIC
    mmltk::backend::imaging::resample mmltk::backend::data)
target_link_libraries(mmltk_backend_media_live
    PUBLIC mmltk::backend::media::declarations
        mmltk::backend::imaging::raster
        mmltk::backend::imaging::annotation
        mmltk::backend::imaging::primitives
        mmltk::backend::media::capture
        mmltk::backend::ml::runtime
        mmltk::frameworks::gpu
        mmltk::frameworks::reflection
    PRIVATE
        mmltk::backend::data
        mmltk::frameworks::serialization
        mmltk::common::io
        mmltk::common::math
        mmltk::common::concurrency
        PkgConfig::MMLTK_SCREEN_GL
        CUDA::cudart
        mmltk::backend::media::video
        Threads::Threads
        mmltk::common::logging
        mmltk::common::system
        mmltk::common::types
)

mmltk_target_cuda_architectures(mmltk_backend_media_live)
set_target_properties(mmltk_backend_media_live PROPERTIES CUDA_SEPARABLE_COMPILATION ON CUDA_RESOLVE_DEVICE_SYMBOLS ON)

# The opt-in desktop acceptance ingress and owning media cases share one fixture.
add_library(mmltk_backend_media_live_capture_fixture STATIC EXCLUDE_FROM_ALL)
mmltk_configure_component(mmltk_backend_media_live_capture_fixture PUBLIC_DECLARATIONS)
mmltk_register_public_headers(mmltk_backend_media_live_capture_fixture
    BASE_DIRS ${CMAKE_SOURCE_DIR} FILES tests/support/live_capture_fixture.h)
mmltk_register_ordinary_sources(mmltk_backend_media_live_capture_fixture
    tests/support/live_capture_fixture.cpp)
target_link_libraries(mmltk_backend_media_live_capture_fixture PUBLIC
    mmltk::backend::media::capture)
mmltk_link_declarations(mmltk_backend_media_live_capture_fixture PRIVATE mmltk_screen_capture_fixture)
mmltk_register_header_isolation(mmltk_backend_media_live_capture_fixture)

add_library(mmltk_backend_media_live_test_support INTERFACE)
mmltk_register_public_headers(mmltk_backend_media_live_test_support
    BASE_DIRS ${CMAKE_SOURCE_DIR}
    FILES tests/support/live_analysis_fixture.h tests/support/live_measurement_fixture.h)
target_link_libraries(mmltk_backend_media_live_test_support INTERFACE
    mmltk_test_support
    mmltk_backend_data_catalog_test_support
    mmltk::backend::media::live)

function(mmltk_add_backend_media_live_tests)
    add_executable(mmltk_backend_media_live_tests EXCLUDE_FROM_ALL)
    mmltk_configure_component(
        mmltk_backend_media_live_tests PRIVATE_DECLARATIONS)
    mmltk_register_retained_module_importers(
        mmltk_backend_media_live_tests
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/live_output_lease.test.cpp)
    mmltk_register_ordinary_sources(mmltk_backend_media_live_tests
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/screen_frame_transfer.test.cpp
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../capture/tests/screen_capture.test.cpp
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../capture/tests/usb_vram_capture.test.cpp)
    mmltk_register_private_headers(mmltk_backend_media_live_tests
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/support/uvc_metadata.h
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/support/live_release_fault.h
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/support/live_usb_overlap.h
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../capture/tests/support/observed_screen.h)
    target_link_libraries(
        mmltk_backend_media_live_tests PRIVATE
        PkgConfig::MMLTK_SCREEN_GL PkgConfig::MMLTK_SCREEN_PW
        mmltk_screen_capture_fixture
        mmltk_frameworks_gpu_test_support
        mmltk_test_support
        mmltk_backend_media_live_test_support
        mmltk_backend_media_live_capture_fixture
        mmltk::backend::imaging::raster
        CUDA::cudart CUDA::cuda_driver)
    target_link_options(mmltk_backend_media_live_tests PRIVATE
        "LINKER:--wrap=fexecve" "LINKER:--wrap=ncclMmltkWriteTail"
        "LINKER:--wrap=pw_stream_dequeue_buffer"
        "LINKER:--wrap=cuMemAllocPitch_v2" "LINKER:--wrap=cuMemcpy3DPeerAsync" "LINKER:--wrap=cuStreamSynchronize" "LINKER:--wrap=cuCtxSetCurrent"
        "LINKER:--wrap=cuMemcpy2D_v2" "LINKER:--wrap=cuMemcpy2DAsync_v2"
        "LINKER:--wrap=cuMemcpy3DPeerAsync_ptsz" "LINKER:--wrap=cuStreamSynchronize_ptsz"
        "LINKER:--wrap=cuMemcpy2D_v2_ptds" "LINKER:--wrap=cuMemcpy2DAsync_v2_ptsz"
        "LINKER:--wrap=cudaEventSynchronize" "LINKER:--wrap=cudaEventDestroy"
        "LINKER:--wrap=cudaStreamDestroy" "LINKER:--wrap=cudaFree"
        "LINKER:--wrap=cudaGraphicsGLRegisterImage" "LINKER:--wrap=cudaGraphicsUnregisterResource"
        "LINKER:--wrap=eglMakeCurrent" "LINKER:--wrap=eglGetProcAddress" "LINKER:--wrap=eglGetError"
        "LINKER:--wrap=glCheckFramebufferStatus" "LINKER:--wrap=cudaLaunchHostFunc" "LINKER:--wrap=cudaStreamSynchronize"
        "LINKER:--wrap=cudaStreamWaitEvent" "LINKER:--wrap=cudaMemcpy2DAsync" "LINKER:--wrap=cudaLaunchKernel"
        "LINKER:--wrap=lstat" "LINKER:--wrap=cudaMemcpyAsync" "LINKER:--wrap=cudaMemcpyBatchAsync" "LINKER:--wrap=cuMemHostRegister_v2" "LINKER:--wrap=cudaMallocPitch" "LINKER:--wrap=cuMemSetAccess")
    catch_discover_tests(
        mmltk_backend_media_live_tests
        TEST_PREFIX "backend::media::live::"
        DISCOVERY_MODE PRE_TEST
        ADD_TAGS_AS_LABELS)
endfunction()

mmltk_register_header_isolation(mmltk_backend_media_live)
mmltk_register_header_isolation(mmltk_backend_media_live_test_support)
