#pragma once
#include "backend/models/rfdetr/inference/prediction/prediction_count.h"
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <c10/core/ScalarType.h>
#include "backend/ml/runtime/analysis_ranking.h"
#include <meta>
#include <vector>
#include "backend/models/rfdetr/core/postprocess.h"
#include "backend/ml/runtime/analysis_storage.h"
#include "backend/ml/runtime/backend_factory.h"

namespace mmltk::backend::models::rfdetr {
class ResolvedClassLayout;

/// Visits mandatory buffers in reflected schema order while the lane retains tensor ownership.
template <class Visitor>
constexpr void visit_required_prediction_planes(Visitor&& visitor) {
  template for (constexpr auto member : ml::runtime::kAnalysisDeviceBufferMembers) {
    if constexpr (ml::runtime::analysis_plane_rule<member>.head ==
                  ml::runtime::AnalysisPlaneHead::Required)
      visitor.template operator()<member>();
  }
}

/// Compile-time order of annotation planes required by every prediction.
inline constexpr auto kRequiredPredictionPlanes = [] consteval {
  std::vector<std::meta::info> members;
  visit_required_prediction_planes([&]<auto member> { members.push_back(member); });
  return std::define_static_array(members);
}();
/// Maps the required plane's schema element type to a Torch tensor dtype.
template <std::meta::info Member>
inline constexpr auto prediction_plane_scalar = [] consteval {
  constexpr auto scalar = ml::runtime::analysis_plane_rule<Member>.scalar;
  static_assert(scalar == ml::runtime::AnalysisElementType::Float32 ||
                scalar == ml::runtime::AnalysisElementType::Int32);
  return scalar == ml::runtime::AnalysisElementType::Float32 ? at::kFloat : at::kInt;
}();

/// Resolves a mandatory annotation field to its postprocessed tensor member at compile time.
consteval std::meta::info prediction_plane_tensor(std::meta::info member) {
  /// Annotation storage type supplying the reflected destination members.
  using Storage = ml::runtime::AnalysisAnnotationStorage;
  if (member == ^^Storage::boxes_xyxy)
    return ^^PostprocessedSelection::boxes;
  if (member == ^^Storage::class_references)
    return ^^PostprocessedSelection::labels;
  if (member == ^^Storage::confidences)
    return ^^PostprocessedSelection::scores;
  throw "missing RF-DETR selection tensor for required analysis plane";
}

/// Finds a selection tensor's required plane position or fails at compile time.
consteval std::size_t prediction_plane_index(std::meta::info tensor) {
  for (std::size_t i = 0; i < kRequiredPredictionPlanes.size(); ++i)
    if (prediction_plane_tensor(kRequiredPredictionPlanes[i]) == tensor)
      return i;
  throw "selection tensor has no required analysis plane";
}

/// Provides the compile-time slot associated with an annotation member.
template <std::meta::info Member>
inline constexpr std::size_t prediction_plane_slot =
    prediction_plane_index(prediction_plane_tensor(Member));
/// Checks the requested candidate prefix against required planes and any supplied color plane,
/// skipping an empty prefix.
void validate_analysis_output(const ml::runtime::AnalysisAnnotationStorage&,
                              std::size_t candidates);
/// Initializes output state and class layout for a fresh analysis result.
void reset_analysis_output(ml::runtime::AnalysisAnnotationStorage&,
                           const ResolvedClassLayout&) noexcept;
/// Resets result metadata before validating the caller's writable prefix.
void prepare_analysis_output(ml::runtime::AnalysisAnnotationStorage&, const ResolvedClassLayout&,
                             std::size_t candidates);
/// Writes selected planes on the borrowed stream and publishes the thresholded count for immediate
/// or replay readback, leaving deferred masks at model resolution.
void deliver_analysis_output(const PostprocessedSelection&, const ResolvedClassLayout&,
                             ml::runtime::AnalysisAnnotationStorage&,
                             ml::runtime::BorrowedCommandStream, PredictionCountStorage&,
                             std::size_t image, bool defer_masks, float confidence_threshold,
                             CountReadback = CountReadback::Immediate);
/// Records provider, raster geometry, precision and optional model heads for ranking work.
void describe_analysis_source(ml::runtime::AnalysisRankingWork&, std::string_view provider,
                              at::ScalarType scalar, std::uint32_t resolution, bool masks,
                              bool keypoints, std::string_view precision);

/// Selects a fixed-size batch, describes optional ranking work and delivers results while returning
/// the retained selection.
template <class Describe>
[[nodiscard]] PostprocessedSelection select_and_deliver_analysis(
    const OutputTensors& tensors, std::size_t limit, bool masks, PostprocessLane& postprocess,
    const ResolvedClassLayout& layout, ml::runtime::AnalysisAnnotationStorage& output,
    ml::runtime::BorrowedCommandStream stream, PredictionCountStorage& counts, std::size_t image,
    bool defer_masks, float threshold, Describe describe,
    CountReadback readback = CountReadback::Immediate) {
  const auto& region = output.source_region;
  auto* ranking = output.ranking ? &*output.ranking : nullptr;
  auto selected = select_output_batch_fixed_size(
      tensors, region.height, region.width, static_cast<std::int64_t>(limit), masks, &postprocess,
      output.proposals_xyxy.address != 0, ranking);
  if (ranking)
    describe(*ranking);
  deliver_analysis_output(selected, layout, output, stream, counts, image, defer_masks, threshold,
                          readback);
  return selected;
}
}  // namespace mmltk::backend::models::rfdetr
