#pragma once
#include "model_fwd.h"
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>
#include "backend/models/rfdetr/contract/model_config.h"
#include "layers/batch_norm_layer.h"
#include "class_layout.h"
#include "artifacts/model_state_load.h"
#include "detection_types.h"
#include "backend/models/rfdetr/contract/training_supervision.h"
#include <torch/ordered_dict.h>

namespace mmltk::backend::models::rfdetr {
namespace test_support {
struct FullTraceTestAccess;
}

/// Pairs a batch of image tensors with an optional spatial padding mask.
struct NestedTensor {
  /// Holds image channels in batch, channel, height and width order.
  torch::Tensor tensors;
  /// Marks padded pixels true and valid pixels false when defined.
  torch::Tensor mask;
  /// Returns the image batch and any defined mask on the requested device.
  [[nodiscard]] NestedTensor to(const torch::Device& device) const;
  /// Returns pinned host storage for the batch and any present mask.
  [[nodiscard]] NestedTensor pin_memory() const;
};

/// Pads a nonempty list of three-axis channel-first tensors to common maximum extents and marks
/// spatial padding.
NestedTensor nested_tensor_from_tensor_list(const std::vector<torch::Tensor>& tensor_list);

/// Describes the original query topology when a fresh transfer changes query count.
struct FreshTransferQueryRetention {
  /// Records source query groups and width, with zero groups marking missing evidence required only
  /// to retain changed query rows.
  SupervisedQueryLayout source_layout{0, 0};
  /// Marks a declared query count so transfer can distinguish explicit topology from inferred
  /// tensor dimensions.
  bool explicit_source_count = false;
};

/// Owns a move-only RF-DETR detector with lane-specific compilation and optional training
/// supervision.
class NativeRfDetrModel final {
public:
  /// Requires a width-compatible layout with named sigmoid classes for optional training
  /// supervision, otherwise permitting unresolved slots.
  explicit NativeRfDetrModel(const NativeRfDetrConfig& config = {}, ModelClassLayout layout = {});
  /// Releases this model’s modules and its references to any shared frozen state.
  ~NativeRfDetrModel();
  /// Prevents implicit cloning of registered tensors and execution caches.
  NativeRfDetrModel(const NativeRfDetrModel&) = delete;
  /// Disallows replacing an existing detector by copying mutable model state.
  NativeRfDetrModel& operator=(const NativeRfDetrModel&) = delete;
  /// Transfers the detector implementation and its lane-specific execution state.
  NativeRfDetrModel(NativeRfDetrModel&&) noexcept;
  /// Releases the previous implementation and takes ownership of the supplied detector.
  NativeRfDetrModel& operator=(NativeRfDetrModel&&) noexcept;
  /// Borrows the detector configuration for the lifetime of its implementation.
  [[nodiscard]] const NativeRfDetrConfig& config() const noexcept;
  /// Borrows the current shared class-layout handle, which may be replaced on successful state
  /// loading.
  [[nodiscard]] const std::shared_ptr<const ResolvedClassLayout>& class_layout() const noexcept;
  /// Seals evaluation weights for sharing by disabling gradients and rejecting later training,
  /// state commits and device moves. Cloning mutable state takes a detached snapshot. Frozen clones
  /// share the snapshot while maintaining independent execution and compilation caches.
  void freeze_inference_weights();
  /// Returns synchronized normalization layers borrowed from this mutable model for its lifetime.
  [[nodiscard]] std::vector<detail::BatchNormLayer> batch_norm_inventory();
  /// Builds an independent evaluation lane, sharing frozen weights or snapshotting mutable tensors
  /// and settling CUDA copies before return.
  [[nodiscard]] std::shared_ptr<NativeRfDetrModel> make_inference_clone(std::int32_t batch_size,
                                                                        CompilationMode mode) const;
  /// Invalidates retained backbone, decoder, segmentation and full-model traces across execution
  /// modes.
  void invalidate_compilation();
  /// Prepares a positive batch for evaluation or mutable training and rejects full tracing with
  /// synchronized training normalization.
  void optimize_for_inference(std::int32_t batch_size = 1, bool for_training = false,
                              CompilationMode mode = CompilationMode::kSelective);
  /// Runs the image batch with optional masks and full outputs by default, reserving final-only
  /// selection for evaluation.
  [[nodiscard]] ModelOutputs forward(const NestedTensor& batch, bool include_masks,
                                     ModelOutputSelection selection = ModelOutputSelection::Full);
  /// Associates modules with an active ONNX export trace and requests all available prediction
  /// heads.
  [[nodiscard]] ModelOutputs forward_for_onnx_trace(const NestedTensor& batch);
  /// Replaces the observation list with actual encoder top-k index tensors in group order and
  /// rejects compiled execution.
  [[nodiscard]] ModelOutputs forward_observed(const NestedTensor& batch, bool include_masks,
                                              std::vector<torch::Tensor>& encoder_indices);
  /// Retains query features for initialized Match-Free supervision outside full-model tracing.
  [[nodiscard]] ModelOutputs forward_for_match_free(const NestedTensor& batch);
  /// Requires initialized denoising supervision in training mode and builds target-dependent
  /// queries from the step identity.
  [[nodiscard]] ModelOutputs forward_with_denoising(const NestedTensor& batch,
                                                    const PreparedTargets& targets,
                                                    const TrainingStepIdentity& identity);
  /// Initializes configured training-only state from the supplied request seed.
  void initialize_training_supervision(std::uint64_t request_seed);
  /// Copies initialization readiness after parameter replication, requiring compatible supervision
  /// topology and an initialized active source.
  void replicate_training_supervision_runtime_from(const NativeRfDetrModel& source);
  /// Computes the configured supervision objective using target counts resident on the prediction
  /// device.
  [[nodiscard]] TrainingLoss supervision_loss(const ModelOutputs& outputs,
                                              const PreparedTargets& targets,
                                              const DeviceLossNormalizer& normalizer,
                                              bool training_mode);
  /// Configures optional supervision measurements for the execution device and accumulation limit.
  void configure_supervision_timing(const SupervisionTimingSetup& setup);
  /// Opens the whole-step timing interval when supervision profiling is configured.
  void begin_supervised_step_timing();
  /// Ends the current supervised step’s measurement and makes it available for later collection.
  void end_supervised_step_timing();
  /// Starts measuring the criterion portion of a supervised step.
  void begin_criterion_timing();
  /// Closes the criterion measurement without requiring an immediate host readback.
  void end_criterion_timing();
  /// Returns completed and outstanding supervision timing counts, both zero without an active
  /// owner.
  [[nodiscard]] SupervisionTimingHandoff harvest_supervision_timing();
  /// Stages and commits exact or partial checkpoint tensors and optionally updates the validated
  /// class layout.
  [[nodiscard]] ModelStateLoadSummary load_normalized_state(
      const std::vector<NormalizedModelStateEntry>& state, bool strict,
      const ModelClassLayout* admitted_layout = nullptr);
  /// Stages without mutation, requiring a source layout for transfers and permitting query
  /// retention only for complete fresh transfers.
  [[nodiscard]] detail::NormalizedModelStateCandidate stage_normalized_state(
      const std::vector<NormalizedModelStateEntry>& state,
      detail::NormalizedModelStateAdmission admission,
      const ResolvedClassLayout* source_layout = nullptr,
      std::optional<FreshTransferQueryRetention> query_retention = std::nullopt);
  /// Applies staged values to this mutable model with rollback of touched tensors on failure.
  void commit_normalized_state(detail::NormalizedModelStateCandidate candidate);
  /// Loads required core state before moving the model to the requested execution device.
  void load_required_core(const std::vector<NormalizedModelStateEntry>& state,
                          const torch::Device& device);
  /// Prepares an encoder-only weight candidate against the mutable model’s registered backbone.
  [[nodiscard]] detail::NormalizedModelStateCandidate stage_encoder_pretraining(
      const std::vector<NormalizedModelStateEntry>& source);
  /// Invalidates traces when changing between native CUDA and reference deformable sampling.
  void set_force_pytorch_deformable_attn(bool value);
  /// Invalidates traces and changes encoder and decoder math attention locally when requested.
  void set_force_math_attention(bool value);
  /// Sets training mode recursively and rejects enabling training on a frozen inference model.
  void train(bool enabled = true);
  /// Switches all registered modules to evaluation behavior without freezing their parameters.
  void eval();
  /// Reports the detector’s current training-mode flag.
  [[nodiscard]] bool is_training() const noexcept;
  /// Moves mutable model state to a device and invalidates compiled graphs when the device changes.
  void to(const torch::Device& device);
  /// Returns parameter handles, including registered child modules by default.
  [[nodiscard]] std::vector<torch::Tensor> parameters(bool recurse = true) const;
  /// Returns parameter handles keyed by registration path with optional recursive traversal.
  [[nodiscard]] torch::OrderedDict<std::string, torch::Tensor> named_parameters(
      bool recurse = true) const;
  /// Shares parameter storage while detaching inactive encoder-only paths in the returned inventory
  /// without altering the model’s gradient flags.
  [[nodiscard]] torch::OrderedDict<std::string, torch::Tensor> named_optimizer_parameters() const;
  /// Returns registered buffer handles by name, recursively including children unless disabled.
  [[nodiscard]] torch::OrderedDict<std::string, torch::Tensor> named_buffers(
      bool recurse = true) const;

private:
  friend struct test_support::FullTraceTestAccess;
  struct Impl;
  /// Keeps model modules and execution resources private under exclusive ownership.
  std::unique_ptr<Impl> impl_;
};
}  // namespace mmltk::backend::models::rfdetr
