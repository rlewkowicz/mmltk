#pragma once
#include <cstddef>
#include "train_recipe.h"
#include "precision.h"
#include "frameworks/reflection/reflected_declarations.h"

namespace mmltk::backend::models::rfdetr {
/// Shares optimization and model sizing inputs between requests and preset defaults.
struct TrainHyperparameters {
  /// Compare batch, query, precision and optimizer execution controls.
  bool operator==(const TrainHyperparameters&) const = default;
  /// Positive images per global training microbatch.
  MMLTK_MINIMUM(std::size_t, 1U) std::size_t batch_size = 1U;
  /// Validation images per batch, inheriting the training size at zero.
  std::size_t val_batch_size = 0U;
  /// Requested object query count, zero for automatic resolution.
  std::size_t num_queries = 0U;
  /// Evaluation detection cap, zero to derive the limit automatically.
  std::size_t eval_max_dets = 0U;
  /// Positive number of training passes over the data.
  MMLTK_MINIMUM(int, 1) int epochs = 1;
  /// Positive accumulation count before an optimizer update.
  MMLTK_MINIMUM(int, 1) int grad_accum_steps = 1;
  /// Nonnegative update time scale for the moving-average decay ramp.
  MMLTK_MINIMUM(int, 0) int ema_tau = 100;
  /// Maximum gradient norm, with zero disabling clipping.
  MMLTK_NONNEGATIVE_DOUBLE MMLTK_PRESENTATION(
      mmltk::frameworks::reflection::PresentationKind::Norm) double clip_max_norm = 0.1;
  /// Moving-average decay factor between zero and one.
  MMLTK_UNIT_DOUBLE MMLTK_PRESENTATION(
      mmltk::frameworks::reflection::PresentationKind::Decay) double ema_decay = 0.993;
  /// Maintain an exponential moving average of model weights.
  bool use_ema = false;
  /// Numerical precision used for training computation.
  ComputePrecision precision = ComputePrecision::Float16;
  /// Keep pretrained encoder parameters fixed during optimization.
  bool freeze_encoder = false;
  /// Request fused parameter updates when supported.
  bool fused_optimizer = true;
};
MMLTK_REFLECT_FIELDS(TrainHyperparameters)

/// Provides the catalog’s training values without mutable override state.
struct PresetTrainingDefaults final : TrainHyperparameters {
  /// Default to four images, 500 evaluation detections, 100 epochs and moving-average weights.
  constexpr PresetTrainingDefaults() {
    batch_size = 4U;
    eval_max_dets = 500U;
    epochs = 100;
    use_ema = true;
  }

  /// Initial optimizer values taken from the AdamW recipe. Mutable overrides belong to each
  /// request.
  TrainRecipeValues recipe = train_recipe(TrainOptimizerKind::AdamW);
  /// Compare the preset’s hyperparameters and optimizer defaults.
  constexpr bool operator==(const PresetTrainingDefaults&) const = default;
};
MMLTK_REFLECT_FIELDS(PresetTrainingDefaults)
}  // namespace mmltk::backend::models::rfdetr
