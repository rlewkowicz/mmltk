#pragma once
#include <memory>
#include <inplace_vector>
#include <vector>
#include <torch/nn/module.h>
#include <torch/types.h>
#include "backend/models/rfdetr/contract/model_config.h"
#include "artifacts/model_state_load.h"

namespace mmltk::backend::models::rfdetr::detail {
/// Defines the interchangeable image encoder boundary before RF-DETR feature projection.
class BackboneEncoder : public torch::nn::Module {
public:
  /// Produces the ordered feature maps selected by the encoder configuration.
  virtual std::vector<torch::Tensor> forward(const torch::Tensor&) = 0;
  /// Requests math attention on this encoder independently of other model instances.
  virtual void set_force_math_attention(bool) = 0;
};

/// Fills a weight tensor in place with inverse-error-function samples scaled for standard deviation
/// 0.02 and clamped to two in magnitude.
void initialize_backbone_weight(torch::Tensor);
/// Constructs the PE-Core encoder for the admitted backbone configuration.
[[nodiscard]] std::shared_ptr<BackboneEncoder> make_pe_core_encoder(const NativeRfDetrConfig&);
/// Selects the PE-Core or DINO implementation from the configured backbone kind.
[[nodiscard]] std::shared_ptr<BackboneEncoder> make_backbone_encoder(const NativeRfDetrConfig&);
/// Prepares a normalized encoder state candidate from pretrained entries before applying model
/// weights.
[[nodiscard]] NormalizedModelStateCandidate stage_encoder_pretraining(
    BackboneEncoder&, const NativeRfDetrConfig&, const std::vector<NormalizedModelStateEntry>&);

/// Combines a registered image encoder with one or two task-specific feature projectors.
class NativeBackboneImpl final : public torch::nn::Module {
public:
  /// Registers the configured encoder and adds a separate cross-attention projector for dual
  /// keypoint mode.
  explicit NativeBackboneImpl(const NativeRfDetrConfig&);
  /// Encodes pixels once and returns the main projected feature followed by optional
  /// cross-attention features.
  [[nodiscard]] std::inplace_vector<torch::Tensor, 2> forward_features(const torch::Tensor&);
  /// Propagates the math attention preference to the registered image encoder.
  void set_force_math_attention(bool);
  /// Stages pretrained entries against this backbone’s encoder while keeping projector state
  /// separate.
  [[nodiscard]] NormalizedModelStateCandidate stage_encoder_pretraining(
      const NativeRfDetrConfig&, const std::vector<NormalizedModelStateEntry>&);

private:
  /// Owns the registered feature extractor shared by both projection paths.
  std::shared_ptr<BackboneEncoder> encoder_;
  /// Maps selected encoder features to the primary model feature width.
  std::shared_ptr<torch::nn::Module> projector_;
  /// Provides a separate projection for cross-attention in dual keypoint mode.
  std::shared_ptr<torch::nn::Module> cross_projector_;
};
}  // namespace mmltk::backend::models::rfdetr::detail
