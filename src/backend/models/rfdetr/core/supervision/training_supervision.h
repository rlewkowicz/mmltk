#pragma once
#include <torch/torch.h>
#include <cstdint>
#include <array>
#include <memory>
#include <optional>
#include <span>
#include <vector>
#include "backend/models/rfdetr/core/detection_types.h"
#include "backend/models/rfdetr/core/artifacts/detail/class_tensor_axes.h"
#include "backend/models/rfdetr/contract/model_config.h"

namespace mmltk::backend::models::rfdetr {
struct PairwiseMaskSamples;
struct LayerMaskSamples;
/// Stabilizes sparse correspondence normalization when no query survives selection.
inline constexpr float kSparseCorrespondenceEpsilon = 1.0e-8F;

/// Pairs differentiable dense target-to-query probabilities with their sparsified weights.
struct MatchFreeCorrespondence {
  /// Contains softmax probabilities over queries for each image, group and padded target.
  torch::Tensor dense;
  /// Contains row-normalized retained affinities with invalid target rows zeroed.
  torch::Tensor sparse_normalized;
};

/// Groups weighted pairwise detection penalties before correspondence reduction.
struct MatchFreeCost {
  /// Measures the target class’s focal penalty with all remaining classes treated as negative.
  torch::Tensor classification;
  /// Measures weighted absolute differences between normalized center-format boxes.
  torch::Tensor box;
  /// Penalizes one minus generalized IoU for each valid target-query pair.
  torch::Tensor giou;
  /// Sums the weighted class and two box penalties for every pair.
  torch::Tensor total;
};

/// Supplies optional explicit random draws matching the padded denoising slot layout.
struct DenoisingVariates {
  /// Provides horizontal and vertical unit draws for bounded center displacement.
  torch::Tensor center;
  /// Provides independent width and height draws for multiplicative size noise.
  torch::Tensor size;
  /// Supplies the per-slot uniform draw compared against the label corruption probability.
  torch::Tensor label_flip;
  /// Provides int64 alternative class ordinals before skipping each original class in multiclass
  /// draws.
  torch::Tensor other_label;
};

/// Reports perturbed decoder labels and boxes together with the noise applied before clipping.
struct DenoisingTransform {
  /// Holds class indices after eligible valid-slot substitutions.
  torch::Tensor labels;
  /// Contains perturbed center coordinates and extents clamped to the unit interval.
  torch::Tensor boxes;
  /// Preserves signed normalized center displacements before the resulting box is clipped.
  torch::Tensor center_offsets;
  /// Preserves the multiplicative width and height factors before clipping.
  torch::Tensor extent_scales;
};

/// Selects entries relative to column maxima of valid row winners using detached comparisons, then
/// normalizes retained differentiable weights per row.
[[nodiscard]] torch::Tensor sparse_match_free_correspondence(const torch::Tensor& dense,
                                                             const torch::Tensor& valid_rows,
                                                             float rho);
/// Perturbs normalized boxes and valid labels with supplied draws after checking target and variate
/// compatibility.
[[nodiscard]] DenoisingTransform transform_denoising_targets(
    const torch::Tensor& original_labels, const torch::Tensor& original_boxes,
    const torch::Tensor& valid_slots, int64_t object_classes,
    const DenoisingSupervisionConfig& config, const DenoisingVariates& variates);

/// Owns optional Match-Free projection networks, denoising embeddings and supervision timing
/// resources.
class TrainingSupervisionImpl final : public torch::nn::Module {
public:
  /// Requires an active valid supervision configuration, positive foreground count and an
  /// admissible denoising allocation.
  explicit TrainingSupervisionImpl(const NativeRfDetrConfig& config, std::int64_t foreground_count);
  /// Adds class-dependent probe and denoising parameter axes for schema-aware state transfer.
  void append_class_axes(std::vector<detail::ClassTensorAxis>& axes) const;
  /// Releases supervision modules, reusable padding arrays and any timing event inventory.
  ~TrainingSupervisionImpl() override;
  /// Initializes enabled branches once with independent tagged seeds and rejects repeated
  /// initialization.
  void initialize(std::uint64_t request_seed);
  /// Marks already copied replica parameters ready exactly once after checking supervision
  /// topology.
  void install_replicated_initialized_runtime(const TrainingSupervisionConfig& source_config);
  /// Reports whether one-shot initialization or replica installation has completed.
  [[nodiscard]] bool initialized() const noexcept;
  /// Reports whether the objective uses learned query correspondence.
  [[nodiscard]] bool match_free_enabled() const noexcept;
  /// Reports whether training is configured to append noisy target replicas.
  [[nodiscard]] bool denoising_enabled() const noexcept;
  /// Skips disabled denoising and otherwise requires initialization, a floating decoder and
  /// nonempty image metadata, returning no queries for zero targets.
  [[nodiscard]] std::optional<DenoisingQueryBatch> prepare_denoising(
      const PreparedTargets& targets, const TrainingStepIdentity& identity,
      const torch::Device& device, c10::ScalarType decoder_dtype,
      const DenoisingVariates* injected_variates = nullptr);
  /// Computes dense and sparse affinities for an initialized Match-Free branch using optional
  /// sampled mask content.
  [[nodiscard]] MatchFreeCorrespondence correspondence(const torch::Tensor& padded_labels,
                                                       const torch::Tensor& padded_boxes,
                                                       const torch::Tensor& valid_rows,
                                                       const torch::Tensor& query_features,
                                                       const PairwiseMaskSamples* masks = nullptr);
  /// Checks grouped layer shapes and returns weighted class and box penalties with invalid target
  /// rows zeroed.
  [[nodiscard]] MatchFreeCost broadcast_cost(const torch::Tensor& padded_labels,
                                             const torch::Tensor& padded_boxes,
                                             const torch::Tensor& valid_rows,
                                             const OutputLayer& layer) const;
  /// Computes enabled supervision branches with a device count normalizer and optional fixed
  /// denoising mask draws in main then auxiliary order.
  [[nodiscard]] TrainingLoss loss(const ModelOutputs& outputs, const PreparedTargets& targets,
                                  const DeviceLossNormalizer& normalizer, bool training_mode,
                                  std::span<const LayerMaskSamples> mask_samples = {});
  /// Sets selective execution independently for training or evaluation mask loss operations.
  void configure_compilation(bool training, bool selective) noexcept;
  /// Requires positive CUDA profiling capacity and disallows replacing or disabling timing with
  /// outstanding intervals.
  void configure_timing(const SupervisionTimingSetup& setup);
  /// Starts the optional whole-step interval and rejects nesting another active step.
  void begin_supervised_step_timing();
  /// Ends a matching supervised-step interval or rejects an unmatched end when timing is active.
  void end_supervised_step_timing();
  /// Records the optional criterion start and rejects overlapping criterion intervals.
  void begin_criterion_timing();
  /// Records the corresponding criterion stop and rejects missing starts when profiling is enabled.
  void end_criterion_timing();
  /// Opens a decoder measurement for denoising work and prevents overlapping decoder scopes.
  void begin_denoising_decoder_timing();
  /// Closes the active denoising decoder measurement with a deferred CUDA stop event.
  void end_denoising_decoder_timing();
  /// Publishes completed event durations without blocking and returns remaining interval counts or
  /// zeros when disabled.
  [[nodiscard]] SupervisionTimingHandoff harvest_timing();

private:
  /// Borrows a cached finite normalized padding box on the selected device outside checkpoint
  /// state.
  [[nodiscard]] const torch::Tensor& dummy_box(const torch::Device& device);
  struct PaddedTargets;
  struct DenoisingScratch;
  class ProbeMlpImpl;
  struct TimingState;
  /// Gathers independent padded rows, requiring device-local metadata for nonempty CUDA targets.
  [[nodiscard]] PaddedTargets pad_targets(const PreparedTargets& targets,
                                          const torch::Device& device, int64_t batch,
                                          bool reuse_construction_scratch);
  /// Encodes ground-truth labels and boxes through the foreground-aware probe network.
  [[nodiscard]] torch::Tensor encode_ground_truth(const torch::Tensor& labels,
                                                  const torch::Tensor& boxes);
  /// Adds optional target-mask-pooled spatial features of the configured hidden width before
  /// projecting target probes.
  [[nodiscard]] torch::Tensor project_ground_truth(const torch::Tensor& encoding,
                                                   const PairwiseMaskSamples* masks = nullptr);
  /// Returns grouped softmax affinities from scaled dot products of target probes and transformed
  /// query features.
  [[nodiscard]] torch::Tensor dense_correspondence(const torch::Tensor& probes,
                                                   const torch::Tensor& query_features);
  /// Produces zero contributions retaining gradient dependencies on active layer outputs and
  /// supervision parameters.
  [[nodiscard]] TrainingLoss empty_loss(const ModelOutputs& outputs) const;
  /// Reconstructs clean classes, boxes and optional masks from valid replicated slots, normalized
  /// by target count and denoising groups.
  [[nodiscard]] TrainingLoss denoising_loss(const DenoisingOutputs& outputs,
                                            const PreparedTargets& targets,
                                            const DeviceLossNormalizer& normalizer,
                                            std::span<const LayerMaskSamples> mask_samples,
                                            bool compiled) const;
  /// Keeps model dimensions, branch choices and objective coefficients fixed for this supervision
  /// owner.
  NativeRfDetrConfig config_;
  /// Gives the number of real object classes available to target probes and denoising labels.
  std::int64_t foreground_count_;
  /// Encodes class identity and normalized box geometry for the Match-Free objective.
  std::shared_ptr<ProbeMlpImpl> ground_truth_mlp_;
  /// Projects captured query content into learned features for target comparison.
  std::shared_ptr<ProbeMlpImpl> query_mlp_;
  /// Maps encoded target probes into the affinity calculation without bias.
  torch::nn::Linear query_projection_{nullptr};
  /// Maps transformed decoder queries into the matching key space without bias.
  torch::nn::Linear key_projection_{nullptr};
  /// Optionally injects pooled segmentation content into the target probe representation.
  torch::nn::Linear mask_projection_{nullptr};
  /// Embeds perturbed foreground class IDs for valid denoising slots.
  torch::nn::Embedding denoising_label_embedding_{nullptr};
  /// Adds a learned task indicator without increasing the ordinary decoder feature width.
  torch::nn::Embedding denoising_task_embedding_{nullptr};
  /// Retains only reusable construction inputs so returned denoising batches may remain
  /// graph-reachable.
  std::unique_ptr<DenoisingScratch> denoising_scratch_;
  /// Owns optional CUDA timing resources sized for the configured accumulation wave.
  std::unique_ptr<TimingState> timing_;
  /// Caches a device-local padding box independently of registered model buffers.
  torch::Tensor dummy_box_;
  /// Remembers whether selective loss tracing is active separately for evaluation and training.
  std::array<bool, 2> selective_{};
  /// Guards one-shot initialization and prevents premature use of supervision weights.
  bool initialized_ = false;
};
}  // namespace mmltk::backend::models::rfdetr
