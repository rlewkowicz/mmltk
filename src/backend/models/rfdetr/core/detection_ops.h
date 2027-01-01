#pragma once
#include "supervision/criterion_terms.h"
#include <torch/types.h>
#include <functional>
#include <utility>
#include <vector>
#include "detection_types.h"
#include "detection_statistics.h"

namespace mmltk::backend::models::rfdetr {
/// Reduces the supplied normalization tensor in place across participating ranks.
using AllReduceTensorFn = std::function<void(torch::Tensor&)>;
/// Returns the mean absolute difference between target counts and query counts with maximum sigmoid
/// probability above one half.
[[nodiscard]] torch::Tensor cardinality_error(const torch::Tensor& logits,
                                              const torch::Tensor& target_counts);
/// Pairs main-output queries with targets per image using configured query groups only during
/// training.
std::vector<std::pair<torch::Tensor, torch::Tensor>> matcher_indices(const ModelOutputs& outputs,
                                                                     const PreparedTargets& targets,
                                                                     const DetectionConfig& config,
                                                                     bool training_mode);
/// Derives the box normalizer from target counts, applies an optional distributed reduction and
/// clamps the divisor to at least one.
CriterionResult detection_loss_terms(const ModelOutputs& outputs, const PreparedTargets& targets,
                                     const DetectionConfig& config, bool training_mode,
                                     bool distributed_enabled,
                                     const AllReduceTensorFn& distributed_all_reduce = {},
                                     DetectionStatisticsPacket::Tensors* statistics = nullptr);
/// Places the supplied scalar normalizer on the logits device before computing detection losses.
CriterionResult detection_loss_terms(const ModelOutputs& outputs, const PreparedTargets& targets,
                                     const DetectionConfig& config, bool training_mode,
                                     double num_boxes_value,
                                     DetectionStatisticsPacket::Tensors* statistics = nullptr);
/// Uses a caller-provided tensor normalizer to evaluate all active layers and optionally collect
/// main-layer statistics.
CriterionResult detection_loss_terms(const ModelOutputs& outputs, const PreparedTargets& targets,
                                     const DetectionConfig& config, bool training_mode,
                                     const torch::Tensor& num_boxes_value,
                                     DetectionStatisticsPacket::Tensors* statistics = nullptr);
/// Sums matching weighted terms, optionally accumulates non-main contributions separately and
/// throws if no weight applies.
torch::Tensor weighted_detection_loss(const CriterionResult& losses, const DetectionConfig& config,
                                      const torch::Device& device,
                                      torch::Tensor* auxiliary_weighted = nullptr);
}  // namespace mmltk::backend::models::rfdetr
