#pragma once
#include "detection_types.h"
#include "keypoint_layout.h"
#include "reflected_tensor_packet.h"

namespace mmltk::backend::models::rfdetr {
/// Groups per-target supervision or Cartesian batch-by-query-by-target pose costs.
struct KeypointLossTerms final {
  /// Measures absolute joint position error normalized by the square root of target area.
  torch::Tensor l1;
  /// Penalizes incorrect predictions of whether a joint is annotated.
  torch::Tensor findable;
  /// Penalizes incorrect predictions of whether a joint is visible.
  torch::Tensor visible;
  /// Scores coordinate residuals under the predicted Gaussian precision.
  torch::Tensor nll;
};

/// Derives tensor traversal order from the four pose objective members.
using KeypointLossPacket = ReflectedTensorPacket<KeypointLossTerms>;
/// Returns matched pose terms while excluding inactive joints and sanitizing invalid location
/// contributions before differentiation.
[[nodiscard]] KeypointLossTerms keypoint_losses(const torch::Tensor& predictions,
                                                const torch::Tensor& targets,
                                                const torch::Tensor& classes,
                                                const torch::Tensor& areas,
                                                const KeypointTensorLayout& layout);
/// Computes separate class-aware joint assignment costs for each query and target pair.
[[nodiscard]] KeypointLossTerms keypoint_matching_cost(const torch::Tensor& predictions,
                                                       const torch::Tensor& targets,
                                                       const torch::Tensor& classes,
                                                       const torch::Tensor& areas,
                                                       const KeypointTensorLayout& layout);
/// Adds each pose cost to the base assignment matrix using its configured coefficient.
[[nodiscard]] torch::Tensor add_keypoint_matching_cost(const torch::Tensor&,
                                                       const KeypointLossTerms&,
                                                       const DetectionConfig&);
}  // namespace mmltk::backend::models::rfdetr
