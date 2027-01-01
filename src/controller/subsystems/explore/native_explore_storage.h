#pragma once
#include <array>
#include <cstddef>
#include "backend/imaging/explore/explore_render_storage.h"
#include "gallery/detail/gallery_buffer_family.h"

namespace mmltk::controller::explore_detail {
class GalleryStream;
/// Provides fixture access to retained thumbnail image storage.
struct NativeExploreStorageTestAccess;

/// Owns physical cache image buffers separately from descriptor and probe resources.
class NativeExploreStorage final {
  friend class GalleryStream;
  friend struct NativeExploreStorageTestAccess;
  /// Tracks reusable GPU capacity for each retained cache plane.
  using Buffer = mmltk::backend::imaging::explore::ExploreHighWaterBuffer;

  /// Groups paired clean and semantic buffer sets for uniform retirement.
  struct Family final {
    /// Holds two device buffers for cached clean image content.
    std::array<Buffer, 2U> cached_clean_;
    /// Holds two device buffers for corresponding cached semantic overlays.
    std::array<Buffer, 2U> cached_semantic_;
  };

  /// Applies allocation binding and checked release to every image buffer.
  GalleryBufferFamily<Family> storage_;

public:
  /// Reports residual image allocation ownership and the first reset failure.
  using Release = GalleryBufferFamily<Family>::Release;
  /// Installs CUDA allocation callbacks across the retained image family.
  void Bind(mmltk::backend::imaging::explore::ExploreCudaAllocationApi) noexcept;
  /// Attempts to reset every cache buffer and reports incomplete release.
  [[nodiscard]] Release ResetChecked() noexcept;
  /// Detects any cache allocation still requiring retirement.
  [[nodiscard]] bool OwnsAllocation() const noexcept;
};
}  // namespace mmltk::controller::explore_detail
