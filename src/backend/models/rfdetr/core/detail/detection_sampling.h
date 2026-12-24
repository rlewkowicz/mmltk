#pragma once
#include "src/backend/models/rfdetr/core/criterion_terms.h"
#include <torch/types.h>
#include <span>
#include <utility>
#include <vector>
#include "src/backend/models/rfdetr/core/detection_types.h"
#include "src/backend/models/rfdetr/core/detection_statistics.h"
#include "training_mask_loss.h"
namespace mmltk::backend::models::rfdetr {
// Optional per-layer draws for deterministic criterion evaluation. Layer order
// is main, auxiliary, encoder; undefined tensors use the production RNG.
struct LayerMaskSamples {
 torch::Tensor matcher;
 torch::Tensor uncertain_candidates;
 torch::Tensor uncertain_random;
};
// Opt-in numerical evidence retains the actual selected operands. It never
// supplies indices, randomness or synchronization to the criterion.
struct MaskLossObservation {
 torch::Tensor image_indices, query_indices, target_indices;
 DirectMaskSamples samples;
};
CriterionResult detection_loss_terms(const ModelOutputs& outputs, const PreparedTargets& targets, const DetectionConfig& config, bool training_mode, const torch::Tensor& num_boxes,
 std::span<const LayerMaskSamples> samples, DetectionStatisticsPacket::Tensors* statistics = nullptr, std::vector<MaskLossObservation>* observation = nullptr);
std::vector<std::pair<torch::Tensor, torch::Tensor>> matcher_indices(
 const ModelOutputs& outputs, const PreparedTargets& targets, const DetectionConfig& config, bool training_mode, const LayerMaskSamples& samples);
}  // namespace mmltk::backend::models::rfdetr
