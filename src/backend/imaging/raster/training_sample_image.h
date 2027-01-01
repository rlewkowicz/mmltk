#pragma once
#include "image_assist.h"
#include "backend/data/mask_run.h"
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace mmltk::backend::data {
struct SampleGeometry;
}

namespace mmltk::backend::imaging::raster {
/// Serialize GPU preparation of training pixels and masks in one reusable worker slot. RGB stays
/// pinned until the next preparation. Only occupied mask words are downloaded.
class TrainingSampleImage final {
public:
  /// Capture the device context and optional worker placement index.
  explicit TrainingSampleImage(frameworks::gpu::DeviceContext, std::size_t worker_index = 0);
  /// Estimate device and pinned mask workspace bytes including page-rounding allowances.
  [[nodiscard]] static std::size_t MaskWorkspaceBytes(const data::SampleGeometry&);
  /// Include retained RGB and potential mask buffers plus perceptual scratch for shrinking
  /// geometry.
  [[nodiscard]] static std::size_t WorkspaceBytes(const data::SampleGeometry&);
  /// Aggregate ceiling of 1048576 foreground runs across one preparation.
  static constexpr std::size_t maximum_mask_runs = 1048576;
  /// Release device and settled transfer resources, sealing custody if cleanup fails.
  ~TrainingSampleImage();
  /// Prevent copying a worker’s allocations and stream.
  TrainingSampleImage(const TrainingSampleImage&) = delete;
  /// Prohibit reassignment of the serialized preparation slot.
  TrainingSampleImage& operator=(const TrainingSampleImage&) = delete;
  /// One optional run list per supplied mask, distinguishing absent from empty support.
  using Masks = std::vector<std::optional<std::vector<data::RLEPair>>>;

  /// Pair borrowed host RGB with owned projected masks.
  struct Read {
    /// Pinned packed RGB valid until the next preparation or destruction.
    std::span<const std::uint8_t> rgb;
    /// Owned foreground intervals projected onto the target canvas.
    Masks masks;
  };

  /// Prepare RGB and masks from one crop. Mask placements use original image coordinates and
  /// require retained custody. Exceeding 65535 runs per mask or the aggregate limit throws.
  [[nodiscard]] Read Prepare(AssistImage, const data::SampleGeometry&,
                             std::span<const AssistInstance> masks = {},
                             AssistLease mask_custody = {});
  /// Project only mask support. Exceeding 65535 runs per mask or the smaller of the caller and
  /// built-in aggregate limits throws.
  [[nodiscard]] Masks PrepareMasks(AssistImage, const data::SampleGeometry&,
                                   std::span<const AssistInstance>, AssistLease mask_custody,
                                   std::size_t maximum_runs);

private:
  /// Validate source geometry and await producer readiness. Bound each mask to 65535 runs and
  /// settle reads before return.
  [[nodiscard]] Read Prepare(AssistImage, const data::SampleGeometry&,
                             std::span<const AssistInstance>, AssistLease, bool rgb,
                             std::size_t maximum_runs);
  struct Impl;
  /// Share the worker state with terminal retirement if completion becomes uncertain.
  std::shared_ptr<Impl> impl_;
};
}  // namespace mmltk::backend::imaging::raster
