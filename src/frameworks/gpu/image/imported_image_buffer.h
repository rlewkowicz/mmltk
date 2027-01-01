#pragma once
#include <cuda.h>
#include <cuda_runtime_api.h>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include "common/io/scoped_fd.h"
#include "device_context.h"
#include "image_workspace.h"
#include "frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"

namespace mmltk::frameworks::gpu {
namespace test_support {
/// Allow fixtures to exercise imported memory release failures.
struct ImportedImageBufferTestAccess;
}  // namespace test_support

/// Retain a graphics allocation's descriptor and context independently of the exporting process.
class ImportedImageBuffer final {
public:
  /// Prepare storage and a private retirement reservation before importing memory.
  ImportedImageBuffer();
  /// Attempt ordered release and quarantine resources on unsafe cleanup.
  ~ImportedImageBuffer() noexcept;
  /// Keep the original mapping under one release owner.
  ImportedImageBuffer(const ImportedImageBuffer&) = delete;
  /// Prevent assignment from bypassing external memory teardown.
  ImportedImageBuffer& operator=(const ImportedImageBuffer&) = delete;
  /// Validate device and layout, import a duplicate and map the allocation. Binding errors throw.
  /// On false, inspect the optional diagnostic and release any partial import.
  [[nodiscard]] bool Import(DeviceContext, mmltk::common::io::ScopedFd, const ImageWorkspaceLayout&,
                            std::uint64_t identity, std::string* error);
  /// Release mapping before external memory and backing, quarantining remaining resources on
  /// failure.
  [[nodiscard]] cudaError_t Release() noexcept;

  /// Return the recorded cleanup failure even after resources moved to quarantine.
  [[nodiscard]] cudaError_t release_failure() const noexcept { return release_failure_; }

  /// Borrow the device address including the image offset, zero without accessible pixels.
  [[nodiscard]] CUdeviceptr data() const noexcept;
  /// Return the imported row stride in bytes or zero after release.
  [[nodiscard]] std::size_t pitch_bytes() const noexcept;

  /// Test for absence of a usable pixel address.
  [[nodiscard]] bool empty() const noexcept { return data() == 0U; }

  /// Return the required allocation size in bytes, including space outside the image.
  [[nodiscard]] std::size_t allocation_size() const noexcept;
  /// Check for retained descriptors or CUDA handles even after partial import.
  [[nodiscard]] bool owns_resources() const noexcept;
  /// Reimport a duplicate backing descriptor in the supplied context or throw.
  [[nodiscard]] std::shared_ptr<ImportedImageBuffer> ImportAlias(DeviceContext) const;

private:
  /// Group every resource that must survive incomplete mapping teardown.
  struct Resources final {
    /// Keep the creating device context alive through CUDA memory destruction.
    std::optional<DeviceContext> context;
    /// Original descriptor held independently of the duplicate consumed by CUDA.
    mmltk::common::io::ScopedFd backing;
    /// External memory object retained until the mapping has been freed.
    CUexternalMemory memory = nullptr;
    /// Address returned for the full allocation, used when freeing the mapping.
    CUdeviceptr mapped_base = 0U;
    /// First pixel address after applying the layout's byte offset.
    CUdeviceptr data = 0U;
    /// Validated metadata reused by descriptor aliases.
    ImageWorkspaceLayout layout;
    /// Physical allocation identifier shared with independent imports of the same backing.
    std::uint64_t identity = 0U;
  };

  /// Driver operations used in ordered release and fault-injection fixtures.
  struct ReleaseOperations final {
    /// Release the unadjusted mapping address before destroying external memory.
    CUresult (*free_mapping)(CUdeviceptr);
    /// Destroy the external allocation handle after successful unmapping.
    CUresult (*destroy_memory)(CUexternalMemory);
  };

  /// Apply the supplied release callbacks, retaining all remaining resources on failure.
  [[nodiscard]] cudaError_t Release(const ReleaseOperations&) noexcept;
  /// Shared physical state transferable intact to terminal retirement.
  std::shared_ptr<Resources> resources_;
  /// Sticky runtime error identifying unsafe import cleanup.
  cudaError_t release_failure_ = cudaSuccess;
  /// Reserved quarantine slot protecting backing and context after release failure.
  ReservedCudaRetirement terminal_;
  friend struct test_support::ImportedImageBufferTestAccess;
};
}  // namespace mmltk::frameworks::gpu
