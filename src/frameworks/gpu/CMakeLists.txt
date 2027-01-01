include(MmltkComponent)
find_package(Vulkan REQUIRED)

mmltk_add_static_component(mmltk::frameworks::gpu)

mmltk_register_headers(mmltk_frameworks_gpu PUBLIC
        cuda/cuda_context_scope.h
        cuda/cuda_custody_status.h
        cuda/cuda_device_scope.h
        cuda/cuda_error.h
        cuda/cuda_high_water_allocation.h
        cuda/cuda_launch.cuh
        cuda/cuda_priority.h
        cuda/device_execution.h
        cuda/device_inventory.h
        cuda/device_telemetry.h
        cuda/resource_owner_command_authority.h
        cuda/terminal_cuda_retirement_authority.h
        cuda/terminal_cuda_retirement_owner.h
        image/external_graphics_timeline.h
        image/device_context.h
        image/image_buffer.h
        image/image_failure.h
        image/image_geometry.h
        image/image_pixel_history.h
        image/image_product_pool.h
        image/image_product_retirement.h
        image/image_source_binding.h
        image/image_types.h
        image/image_workspace.h
        image/image_workspace_access.h
        image/imported_image_buffer.h
        memory/device_dma_pool.h
        memory/device_dma_session.h
        memory/dma_backing.h
        memory/dma_capability.h
        memory/dma_facts.h
        memory/gdr_mapped_buffer.h
        memory/pinned_host_buffer.h
        memory/virtual_device_allocation.h
        runtime/product_revision_sequence.h
        runtime/system_image_model.h
        runtime/system_image_runtime.h
        runtime/system_image_worker.h
)
mmltk_register_ordinary_sources(
    mmltk_frameworks_gpu
    cuda/cuda_runtime.cpp
    cuda/device_execution.cpp
    cuda/device_telemetry.cpp
    cuda/terminal_cuda_retirement_owner.cpp
    image/external_graphics_timeline.cpp
    image/image_buffer.cpp
    image/image_pixel_history.cpp
    image/image_product_pool.cpp
    image/image_source_binding.cpp
    image/image_transfer_timer.cpp
    image/image_workspace.cpp
    image/imported_image_buffer.cpp
    memory/detail/gdr_buffer_backend.cpp
    memory/dma_capability.cpp
    memory/device_dma_buffer.cpp
    memory/device_dma_pool.cpp
    memory/device_dma_session.cpp
    memory/gdr_mapped_buffer.cpp
    memory/pinned_host_buffer.cpp
    memory/virtual_device_allocation.cpp
    runtime/system_image_runtime.cpp
    runtime/system_image_worker.cpp)
mmltk_register_headers(mmltk_frameworks_gpu PRIVATE
    cuda/opaque_cuda_memory.h
    image/image_transfer_timer.h
    memory/detail/dma_receipt_watch.h
    memory/detail/gdr_buffer_backend.h
    memory/detail/nccl_publication.h
    memory/device_dma_buffer.h
)

# The pinned MIT NVIDIA header uses the kernel's drm/ include prefix.
find_path(MMLTK_DRM_INCLUDE_DIR drm.h PATH_SUFFIXES libdrm REQUIRED)
file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/uapi")
file(CREATE_LINK "${MMLTK_DRM_INCLUDE_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/uapi/drm" SYMBOLIC)
target_include_directories(mmltk_frameworks_gpu PRIVATE
    "${CMAKE_CURRENT_BINARY_DIR}/uapi" "${CMAKE_SOURCE_DIR}/platform/gpu-dma")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${CMAKE_SOURCE_DIR}/platform/gpu-dma/sources.lock.json"
    "${CMAKE_SOURCE_DIR}/platform/gpu-dma/uapi/nv_drm_common_ioctl.h"
    "${CMAKE_SOURCE_DIR}/docker/nvidia-payload.json")
file(READ "${CMAKE_SOURCE_DIR}/platform/gpu-dma/sources.lock.json" _dma_lock)
set(_dma_package "${CMAKE_SOURCE_DIR}/platform/gpu-dma")
file(STRINGS "${_dma_package}/package-files.txt" _dma_inventory)
set(_dma_inputs "")
foreach(_name IN LISTS _dma_inventory)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_dma_package}/${_name}")
    file(SHA256 "${_dma_package}/${_name}" _digest)
    string(APPEND _dma_inputs "${_digest}")
endforeach()
string(SHA256 _dma_selection "${_dma_inputs}")
foreach(_input IN ITEMS docker/nvidia-payload.json platform/gpu-dma/uapi/nv_drm_common_ioctl.h
        platform/gpu-dma/uapi/linux/io_uring.h platform/gpu-dma/uapi/linux/io_uring/zcrx.h platform/gpu-dma/nvme/nvme_vram_uapi.h platform/gpu-dma/usb/usb_vram_uapi.h)
    string(JSON _expected GET "${_dma_lock}" input_sha256 "${_input}")
    file(SHA256 "${CMAKE_SOURCE_DIR}/${_input}" _digest)
    if(NOT _digest STREQUAL _expected)
        message(FATAL_ERROR "GPU DMA input identity differs: ${_input}")
    endif()
endforeach()
string(JSON _dma_uapi GET "${_dma_lock}" input_sha256 platform/gpu-dma/uapi/nv_drm_common_ioctl.h)
string(JSON _file_uapi GET "${_dma_lock}" input_sha256 platform/gpu-dma/uapi/linux/io_uring.h)
string(JSON _usb_uapi GET "${_dma_lock}" input_sha256 platform/gpu-dma/usb/usb_vram_uapi.h)
string(JSON _raw_uapi GET "${_dma_lock}" input_sha256 platform/gpu-dma/nvme/nvme_vram_uapi.h)
string(JSON _dma_donor GET "${_dma_lock}" input_sha256 docker/nvidia-payload.json)
set_property(SOURCE memory/dma_capability.cpp APPEND PROPERTY COMPILE_DEFINITIONS
    MMLTK_FILE_DMA_UAPI="${_file_uapi}"
    MMLTK_USB_DMA_UAPI="${_usb_uapi}"
    MMLTK_RAW_DMA_UAPI="${_raw_uapi}"
    MMLTK_DMA_SELECTION="${_dma_selection}"
    MMLTK_DMA_UAPI="${_dma_uapi}"
    MMLTK_DMA_DONOR="${_dma_donor}")

target_link_libraries(mmltk_frameworks_gpu
    PUBLIC
        mmltk::common::io
        mmltk::common::logging
        mmltk::common::system
        mmltk::common::types
        mmltk::frameworks::reflection
        CUDA::cudart
    PRIVATE
        CUDA::cuda_driver
        Vulkan::Vulkan
        "${MMLTK_NVIDIA_native_ROOT}/lib/libnccl.so"
        mmltk::frameworks::process
        mmltk::frameworks::serialization
        nlohmann_json
        ${CMAKE_DL_LIBS}
        mmltk_gdrcopy
)
mmltk_register_header_isolation(mmltk_frameworks_gpu)
mmltk_target_precompiled_headers(mmltk_frameworks_gpu std linux)

add_library(mmltk_frameworks_gpu_test_support INTERFACE)
mmltk_register_headers(mmltk_frameworks_gpu_test_support PUBLIC tests/fake_image_backend.h tests/device_execution_fixture.h
    tests/dma_test_fixture.h tests/pinned_host_fault.h tests/terminal_retirement_fixture.h)
target_link_libraries(mmltk_frameworks_gpu_test_support INTERFACE
    mmltk::frameworks::gpu mmltk_test_support)

## Register GPU resource, DMA and image interoperability tests with CUDA and Vulkan fixtures.
function(mmltk_add_frameworks_gpu_tests)
    set(tests "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests")
    mmltk_register_header_isolation(mmltk_frameworks_gpu_test_support)
    mmltk_add_test_support(mmltk_frameworks_gpu_hardware_test_support)
    mmltk_register_headers(mmltk_frameworks_gpu_hardware_test_support PUBLIC ${tests}/vulkan_workspace_fixture.h)
    mmltk_register_ordinary_sources(mmltk_frameworks_gpu_hardware_test_support
        ${tests}/vulkan_workspace_fixture.cpp)
    target_link_libraries(mmltk_frameworks_gpu_hardware_test_support PUBLIC
        mmltk_frameworks_gpu_test_support CUDA::cuda_driver Vulkan::Vulkan)
    mmltk_add_catch_suite(mmltk_frameworks_gpu_tests "frameworks::gpu::")
    target_include_directories(mmltk_frameworks_gpu_tests PRIVATE ${CMAKE_SOURCE_DIR}/third_party/gdrcopy/src)
    mmltk_register_ordinary_sources(
        mmltk_frameworks_gpu_tests
        ${tests}/product_transaction.test.cpp
        ${tests}/receiver_copy.test.cpp
        ${tests}/workspace_interop.test.cpp
        ${tests}/image_execution_retirement.test.cpp
        ${tests}/device_execution.test.cpp
        ${tests}/device_dma_buffer.test.cpp
        ${tests}/pinned_host_buffer.test.cpp
        ${tests}/gdr_mapped_buffer.test.cpp)
    target_link_libraries(
        mmltk_frameworks_gpu_tests PRIVATE
        mmltk_test_support
        mmltk::frameworks::gpu
        mmltk_frameworks_gpu_test_support
        CUDA::cuda_driver
        mmltk_frameworks_gpu_hardware_test_support)
endfunction()
