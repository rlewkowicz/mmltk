include(MmltkComponent)

mmltk_add_static_component(mmltk::backend::media::live)

mmltk_register_headers(mmltk_backend_media_live PUBLIC samples/live_sample_collector.h samples/live_training_sample.h decision/live_detection_completion.h decision/live_class_routing.h drawing/live_held_renderer.h drawing/live_drawing_storage.h drawing/live_skeleton_drawing.h live_decision.h ingress/live_capture.h live_dispatch.h timing/live_performance_window.h timing/live_measurement.h analysis_duration.h live_analysis_measurement.h timing/live_display_timing.h live_types.h analysis/live_analysis_product.h analysis/live_analysis_providers.h overlay/manual_overlay_document.h live_session_controller.h)
mmltk_register_ordinary_sources(
    mmltk_backend_media_live
    samples/live_training_sample.cpp
    samples/live_sample_collector.cpp
    decision/live_class_routing.cpp
    decision/live_detection_completion.cpp
    drawing/live_held_renderer.cpp
    drawing/live_drawing_storage.cpp
    decision/live_detection_policy.cpp
    ingress/live_capture.cpp
    ingress/phone_capture.cpp
    gpu/live_gpu_pipeline.cpp
    gpu/live_gpu_pipeline.cu
    timing/live_display_timing.cpp
    decision/live_tracker.cpp
    timing/live_frame_pacer.cpp
    live_types.cpp
    analysis/live_analysis_product.cpp
    live_state_signal.cpp
    workspace_frame_signal.cpp
    overlay/manual_overlay_document.cpp
)
mmltk_register_module_consumers(mmltk_backend_media_live
    drawing/live_instance_drawing.cpp drawing/live_skeleton_drawing.cpp decision/live_decision_worker.cpp gpu/live_device_types.cpp ingress/screen_frame_transfer.cpp analysis/live_analyzer_worker.cpp drawing/live_compositor.cpp overlay/live_manual_overlay_worker.cpp live_processing.cpp live_session_controller.cpp ingress/live_video_ingress.cpp ingress/live_raw_frame_cache.cpp timing/live_measurement.cpp)
mmltk_register_headers(mmltk_backend_media_live PRIVATE
    ../screen_egl.h
    drawing/detail/live_instance_drawing.h
    decision/live_decision_worker.h
    decision/live_tracker.h
    timing/live_frame_pacer.h
    analysis/live_analyzer_worker.h
    gpu/live_gpu_publication.h
    gpu/live_gpu_pipeline.h
    timing/live_performance.h
    analysis/analysis_frame.h
    analysis/analysis_copy_batch.h
    drawing/detail/live_compositor_owner.h
    gpu/live_device_types.h
    ingress/live_raw_frame_cache.h
    overlay/live_manual_overlay_worker.h
    detail/live_output_callback_lifetime.h
    gpu/live_physical_retirement.h
    detail/live_state_signal.h
    detail/live_region.h
    ingress/phone_capture.h
    detail/live_session_owner.h
    gpu/live_slot_state.h
    ingress/screen_frame_transfer.h
    ingress/live_video_ingress.h
    drawing/detail/overlay_palette.h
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
        mmltk::common::types
    PRIVATE
        mmltk::backend::data
        mmltk::frameworks::serialization
        mmltk::common::io
        mmltk::common::math
        mmltk::common::concurrency
        PkgConfig::MMLTK_SCREEN_GL
        CUDA::cudart
        mmltk::backend::media::video
        mmltk_phone mmltk::backend::media::codec
        Threads::Threads
        mmltk::common::logging
        mmltk::common::system
)

mmltk_target_cuda_architectures(mmltk_backend_media_live)
set_target_properties(mmltk_backend_media_live PROPERTIES CUDA_SEPARABLE_COMPILATION ON CUDA_RESOLVE_DEVICE_SYMBOLS ON)

# The opt-in desktop acceptance ingress and owning media cases share one fixture.
mmltk_add_test_support(mmltk_backend_media_live_capture_fixture)
mmltk_register_headers(mmltk_backend_media_live_capture_fixture PUBLIC tests/support/live_capture_fixture.h)
mmltk_register_ordinary_sources(mmltk_backend_media_live_capture_fixture
    tests/support/live_capture_fixture.cpp)
target_link_libraries(mmltk_backend_media_live_capture_fixture PUBLIC
    mmltk::backend::media::capture)
mmltk_link_declarations(mmltk_backend_media_live_capture_fixture PRIVATE mmltk_screen_capture_fixture)
mmltk_register_header_isolation(mmltk_backend_media_live_capture_fixture)

add_library(mmltk_backend_media_live_test_support INTERFACE)
mmltk_register_headers(mmltk_backend_media_live_test_support PUBLIC tests/support/live_analysis_fixture.h tests/support/live_measurement_fixture.h)
target_link_libraries(mmltk_backend_media_live_test_support INTERFACE
    mmltk_test_support
    mmltk_backend_data_catalog_test_support
    mmltk::backend::media::live)

## Register the Live capture and output lease suite with its device fixtures and wrapped external
## calls.
function(mmltk_add_backend_media_live_tests)
    set(tests "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests")
    mmltk_add_catch_suite(mmltk_backend_media_live_tests "backend::media::live::")
    target_include_directories(mmltk_backend_media_live_tests PRIVATE
        ${CMAKE_SOURCE_DIR}/platform/gpu-dma ${CMAKE_SOURCE_DIR}/third_party/firefox)
    mmltk_register_module_consumers(
        mmltk_backend_media_live_tests
        ${tests}/live_output_lease.test.cpp)
    mmltk_register_ordinary_sources(mmltk_backend_media_live_tests
        ${tests}/phone_capture.test.cpp
        ${tests}/screen_frame_transfer.test.cpp
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../capture/tests/screen_capture.test.cpp
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../capture/tests/usb_vram_capture.test.cpp)
    mmltk_register_headers(mmltk_backend_media_live_tests PRIVATE
        ${tests}/support/uvc_metadata.h
        ${tests}/support/live_release_fault.h
        ${tests}/support/live_usb_overlap.h
        ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../capture/tests/support/observed_screen.h)
    target_link_libraries(
        mmltk_backend_media_live_tests PRIVATE
        PkgConfig::MMLTK_SCREEN_GL PkgConfig::MMLTK_SCREEN_PW mmltk::backend::media::codec
        mmltk_screen_capture_fixture
        mmltk_frameworks_gpu_test_support
        mmltk_test_support
        mmltk_backend_media_live_test_support
        mmltk_backend_media_live_capture_fixture
        mmltk::backend::models::rfdetr::contract
        mmltk::backend::imaging::raster
        CUDA::cudart CUDA::cuda_driver)
    target_link_options(mmltk_backend_media_live_tests PRIVATE
        "LINKER:--wrap=mmltk_phone_open" "LINKER:--wrap=mmltk_phone_read" "LINKER:--wrap=mmltk_phone_close" "LINKER:--wrap=mmltk_phone_resync" "LINKER:--wrap=mmltk_phone_view"
        "LINKER:--wrap=fexecve" "LINKER:--wrap=ncclMmltkWriteTail"
        "LINKER:--wrap=pw_stream_dequeue_buffer"
        "LINKER:--wrap=cuMemAllocPitch_v2" "LINKER:--wrap=cuMemcpy3DPeerAsync" "LINKER:--wrap=cuStreamSynchronize" "LINKER:--wrap=cuCtxSetCurrent"
        "LINKER:--wrap=cuMemcpy2D_v2" "LINKER:--wrap=cuMemcpy2DAsync_v2"
        "LINKER:--wrap=cuMemcpy3DPeerAsync_ptsz" "LINKER:--wrap=cuStreamSynchronize_ptsz"
        "LINKER:--wrap=cuMemcpy2D_v2_ptds" "LINKER:--wrap=cuMemcpy2DAsync_v2_ptsz"
        "LINKER:--wrap=cudaEventSynchronize" "LINKER:--wrap=cudaEventDestroy"
        "LINKER:--wrap=cudaStreamDestroy" "LINKER:--wrap=cudaFree"
        "LINKER:--wrap=cudaGLGetDevices" "LINKER:--wrap=cudaGraphicsMapResources"
        "LINKER:--wrap=cudaGraphicsGLRegisterImage" "LINKER:--wrap=cudaGraphicsUnregisterResource"
        "LINKER:--wrap=eglMakeCurrent" "LINKER:--wrap=eglGetProcAddress" "LINKER:--wrap=eglGetError"
        "LINKER:--wrap=glCheckFramebufferStatus" "LINKER:--wrap=cudaLaunchHostFunc" "LINKER:--wrap=cudaStreamSynchronize"
        "LINKER:--wrap=cudaStreamWaitEvent" "LINKER:--wrap=cudaMemcpy2DAsync" "LINKER:--wrap=cudaLaunchKernel"
        "LINKER:--wrap=lstat" "LINKER:--wrap=cudaMemcpyAsync" "LINKER:--wrap=cudaMemcpyBatchAsync" "LINKER:--wrap=cuMemHostRegister_v2" "LINKER:--wrap=cudaMallocPitch" "LINKER:--wrap=cuMemSetAccess")
    mmltk_register_header_isolation(mmltk_backend_media_live_tests)
endfunction()

mmltk_register_header_isolation(mmltk_backend_media_live)
mmltk_register_header_isolation(mmltk_backend_media_live_test_support)
