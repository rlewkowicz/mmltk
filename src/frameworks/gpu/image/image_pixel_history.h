#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <stop_token>
#include <utility>
#include "image_geometry.h"
#include "image_source_binding.h"
#include "image_types.h"
#include "frameworks/gpu/memory/device_dma_pool.h"
#include "frameworks/gpu/memory/dma_backing.h"

namespace mmltk::frameworks::gpu {
class DeviceContext;

/// Immutable original pixels retained independently of later presentation edits. Charge the patch
/// separately for its source generation. The pointer conveys no DMA or graphics claim.
struct ImagePreimage final {
  /// Keep the saved image bytes alive through all preimage references.
  const std::shared_ptr<const void> storage;
  /// Borrow the source pool responsible for the original grant.
  DeviceDmaPool* const pool;
  /// Preserve source generation and allocation metadata before the first edit.
  const DmaGrant original;
  /// Root source view against which later nested crops are resolved.
  const SourceImageView crop;
  /// Packed clean image backed by the retained storage.
  const ImagePlaneView saved;
  /// Require sharing the immutable preimage through its existing owner.
  ImagePreimage(const ImagePreimage&) = delete;

private:
  friend class ImagePixelHistory;

  /// Bind the retained backup to its exact source grant and crop.
  ImagePreimage(std::shared_ptr<const void> memory, DeviceDmaPool* owner, DmaGrant grant,
                SourceImageView view, ImagePlaneView plane)
      : storage(std::move(memory)), pool(owner), original(grant), crop(view), saved(plane) {}
};

/// Maintain bounded GPU snapshots and undo for serialized in-place image edits.
class ImagePixelHistory final {
  struct State;

public:
  /// Distinguish unavailable history, pending backup, completed edits and failure.
  enum class Snapshot : std::uint8_t {
    /// No current snapshot is available for completion or undo.
    Unavailable,
    /// Backup was submitted and must settle before destructive drawing.
    Pending,
    /// At least one completed edit can be undone.
    Ready,
    /// Snapshot or edit processing failed, with recovery reported separately.
    Failed
  };
  /// Draw into the supplied device plane on the given stream.
  using Draw = std::function<void(ImagePlaneView, std::uintptr_t)>;
  /// Receive transfer boundary measurements without taking ownership of the pixels.
  using Observe = decltype(ImageSourceBinding::observe_transfer);
  /// Require 1 byte through one DMA slot for history. The optional patch limit applies before
  /// allocation rounding.
  explicit ImagePixelHistory(DeviceContext, std::size_t bytes,
                             std::size_t patch_limit = kDmaSlotBytes);
  /// Roll back unfinished work and quarantine a pool left with committed edits.
  ~ImagePixelHistory() noexcept;
  /// Keep the mutable history and source lease under one owner.
  ImagePixelHistory(const ImagePixelHistory&) = delete;
  /// Prevent overwriting an active edit or its rollback chain.
  ImagePixelHistory& operator=(const ImagePixelHistory&) = delete;
  /// Reserve an exclusive edit and enqueue the backup, returning false on refused admission. Keep
  /// the same reader alive through completion. The rendering owner serializes edits and undo
  /// requests.
  [[nodiscard]] bool Begin(DmaImageRead&, ImageRegion damage, std::uintptr_t source_ready = 0,
                           Observe = nullptr, ImageTransferProbe = {});
  /// Settle the backup before drawing and publish the edited read, rolling back and returning false
  /// on cancellation.
  [[nodiscard]] bool Finish(DmaImageRead&, const Draw&, std::stop_token cancel = {});
  /// Request cancellation of a matching pending edit or restore the last committed snapshot
  /// synchronously.
  [[nodiscard]] bool Undo(DmaImageRead&);
  /// Inspect the current snapshot state without synchronizing GPU work.
  [[nodiscard]] Snapshot status() const noexcept;
  /// Report whether the last failure was safely rolled back and classified as recoverable.
  [[nodiscard]] bool rolled_back() const noexcept;
  /// Count retained original and resident secondary patch bytes together.
  [[nodiscard]] std::size_t resident_bytes() const noexcept;
  /// Return the retained root's byte size rounded to 4096, or zero when released.
  [[nodiscard]] std::size_t reserved_bytes() const noexcept;
  /// Report the actual resident size of secondary patch storage in bytes.
  [[nodiscard]] std::size_t patch_bytes() const noexcept;
  /// Share the immutable original while at least one committed edit remains.
  [[nodiscard]] std::shared_ptr<const ImagePreimage> Original() const noexcept;
  /// Clear idle history only when no edits, external borrowers or terminal failures remain.
  [[nodiscard]] bool Reset() noexcept;

private:
  /// Exclusive owner of the editing stream, lease references and snapshot storage.
  std::unique_ptr<State> state_;
};
}  // namespace mmltk::frameworks::gpu
