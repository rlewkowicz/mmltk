#pragma once
#include <cstddef>
#include <cstdint>
#include "controller/presentation/runtime/visual_diagnostics.h"
#include <memory>
#include <unordered_map>
#include "frameworks/gpu/memory/pinned_host_buffer.h"
#include "backend/imaging/explore/explore_render_storage.h"

namespace mmltk::controller::explore_detail {
/// Ensures minimum byte capacity or throws and optionally reports actual growth.
void ensure_gallery_buffer(mmltk::backend::imaging::explore::ExploreHighWaterBuffer&, std::size_t,
                           const char*, VisualDiagnosticSink, int, std::uint64_t);

/// Retains pinned allocation owners behind the gallery storage callback interface.
class ExploreHostAllocations final {
public:
  /// Returns device and pinned callbacks borrowing this allocation registry.
  [[nodiscard]] mmltk::backend::imaging::explore::ExploreCudaAllocationApi api() noexcept;

private:
  /// Allocates at least one pinned byte and reports allocation failure through CUDA status.
  static mmltk::backend::imaging::explore::ExploreStorageStatus Allocate(void*, void**,
                                                                         std::size_t) noexcept;
  /// Rejects unknown addresses and drops ownership only after successful settled release.
  static mmltk::backend::imaging::explore::ExploreStorageStatus Release(void*, void*) noexcept;
  /// Maps issued pinned addresses to their corresponding live host buffers.
  std::unordered_map<void*, std::unique_ptr<mmltk::frameworks::gpu::PinnedHostBuffer>> allocations_;
};
}  // namespace mmltk::controller::explore_detail
