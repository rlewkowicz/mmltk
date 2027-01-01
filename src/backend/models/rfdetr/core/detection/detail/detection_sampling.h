#pragma once
#include "backend/models/rfdetr/core/supervision/criterion_terms.h"
#include <torch/types.h>
#include <span>
#include <utility>
#include <vector>
#include "backend/models/rfdetr/core/detection_types.h"
#include "backend/models/rfdetr/core/detection_statistics.h"

namespace mmltk::backend::models::rfdetr {
/// Supplies optional normalized point draws for one output layer, leaving undefined draws to the
/// criterion’s sampler.
struct LayerMaskSamples {
  /// Selects common points for scoring mask pairs during assignment.
  torch::Tensor matcher;
  /// Provides candidate locations to rank by prediction uncertainty.
  torch::Tensor uncertain_candidates;
  /// Supplies the uniformly sampled remainder after uncertain points have been chosen.
  torch::Tensor uncertain_random;
};

/// Retains the prediction and target values evaluated at identical mask points.
struct DirectMaskSamples {
  /// Contains differentiable point logits for each matched prediction.
  torch::Tensor logits;
  /// Contains target mask samples aligned with the selected logits.
  torch::Tensor targets;
  /// Preserves the normalized point locations actually chosen for the loss.
  torch::Tensor coordinates;
};

/// Captures selected operands for numerical inspection without controlling assignment or sampling.
struct MaskLossObservation {
  /// Identifies the batch image of each observed mask pair.
  torch::Tensor image_indices;
  /// Locates the matched prediction within its image’s queries.
  torch::Tensor query_indices;
  /// Indexes the physical target inventory across images.
  torch::Tensor target_indices;
  /// Retains detached point logits with the corresponding labels and locations.
  DirectMaskSamples samples;
};

/// Computes normalized losses with optional per-layer draws ordered main, auxiliary then encoder
/// and can retain mask observations.
CriterionResult detection_loss_terms(const ModelOutputs& outputs, const PreparedTargets& targets,
                                     const DetectionConfig& config, bool training_mode,
                                     const torch::Tensor& num_boxes,
                                     std::span<const LayerMaskSamples> samples,
                                     DetectionStatisticsPacket::Tensors* statistics = nullptr,
                                     std::vector<MaskLossObservation>* observation = nullptr);
/// Matches main-layer queries using the supplied mask draw for reproducible costs.
std::vector<std::pair<torch::Tensor, torch::Tensor>> matcher_indices(
    const ModelOutputs& outputs, const PreparedTargets& targets, const DetectionConfig& config,
    bool training_mode, const LayerMaskSamples& samples);
}  // namespace mmltk::backend::models::rfdetr
