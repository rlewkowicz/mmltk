#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <stop_token>
#include <vector>
#include "compiled/compiled_dataset.h"
#include "compiled/compiled_format.h"

namespace mmltk::backend::data {
namespace tensor {
struct Extent;
class Object;
}  // namespace tensor

/// Read projected image pixels on demand from a retained tensor split.
class ProjectedImages final {
public:
  /// Validate the projection binding and prepare per-axis sampling tables for the output geometry.
  ProjectedImages(std::shared_ptr<const tensor::Object>, const ProjectionBinding&,
                  const FileHeader&);

  /// Borrow the shared source owner behind this projection.
  [[nodiscard]] const std::shared_ptr<const tensor::Object>& source() const noexcept {
    return source_;
  }

  /// Resolve the referenced source slot and check dimensions, annotation identity and instance
  /// counts before returning its image range.
  [[nodiscard]] tensor::Extent address(const ImageEntry&) const;
  /// Resample into caller-provided planar floats and return false on cancellation.
  [[nodiscard]] bool render(const ImageEntry&, std::span<float>, std::stop_token) const;
  /// Resample one bounded image range into aligned whole-float host storage or call the supplied
  /// writer for other ranges, returning false on cancellation.
  [[nodiscard]] bool gather(const tensor::Extent&, std::size_t relative,
                            const CompiledDataset::UsedRange&, CompiledDataset::ImageDestination,
                            std::stop_token) const;

private:
  /// Describe the two neighbors and interpolation weight for one destination coordinate.
  struct Tap {
    /// Index the first contributing source position.
    std::uint32_t first;
    /// Index the neighboring source position after border handling.
    std::uint32_t second;
    /// Weight the second sample in the linear interpolation.
    float fraction;
  };

  /// Pin the tensor generation while projected reads borrow its mapped pixels.
  std::shared_ptr<const tensor::Object> source_;
  /// Cache source neighbors and weights for each target column.
  std::vector<Tap> x_;
  /// Cache source neighbors and weights for each target row.
  std::vector<Tap> y_;
  /// Borrow the mapped float pixels of a checked source image extent.
  [[nodiscard]] const float* pixels(const tensor::Extent&) const;
  /// Compute the requested planar element range with bilinear interpolation and check cancellation
  /// between row segments.
  [[nodiscard]] bool resize(const float*, std::size_t first, std::span<float>,
                            std::stop_token) const;
};
}  // namespace mmltk::backend::data
