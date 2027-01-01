#pragma once

namespace mmltk::backend::models::rfdetr {
/// Defines the contiguous float channel order shared by Torch pose tensors and CUDA kernels. Member
/// offsets and record size in float units define channel indices and width. Findability and
/// visibility remain logits. Precision uses raw Cholesky parameters.
struct KeypointPrediction final {
  /// Stores the horizontal joint coordinate in the current prediction frame.
  float x = 0.0F;
  /// Stores the vertical joint coordinate in the current prediction frame.
  float y = 0.0F;
  /// Predicts whether the joint is annotated before sigmoid conversion.
  float findable_logit = 0.0F;
  /// Predicts whether the joint is visible before sigmoid conversion.
  float visible_logit = 0.0F;
  /// Stores the logarithm of the first diagonal entry of the precision factor.
  float log_l11 = 0.0F;
  /// Stores the unconstrained lower off-diagonal of the precision factor.
  float l21 = 0.0F;
  /// Stores the logarithm of the second diagonal entry of the precision factor.
  float log_l22 = 0.0F;
  /// Contributes to the classifier score of the joint’s physical class when active.
  float class_logit = 0.0F;
};
}  // namespace mmltk::backend::models::rfdetr
