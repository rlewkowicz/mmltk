#pragma once
#include <ATen/core/ATen_fwd.h>
#include <c10/core/ScalarType.h>
#include <cstddef>
#include <filesystem>
#include <memory>
#include <span>
#include <stop_token>
#include "backend/ml/runtime/analysis_storage.h"
#include "backend/ml/runtime/backend_factory.h"
#include "backend/models/rfdetr/contract/model_config.h"
#include "backend/models/rfdetr/contract/precision.h"
#include "backend/models/rfdetr/contract/postprocess_selection.h"
#include <optional>
#include "frameworks/gpu/memory/pinned_host_buffer.h"

namespace mmltk::backend::models::rfdetr {
class ClassArtifactAdmission;
class ResolvedClassLayout;
struct ModelArtifactRequest;
struct PostprocessedSelection;
struct ResolvedModelArtifacts;

/// Specifies native inference batch, compilation, precision and result policies.
struct NativeInferenceOptions {
  /// Per-image candidate budget, with zero selecting the loaded model’s default.
  std::size_t maximum_detections;
  /// Number of input images the lane is prepared to execute together.
  std::size_t batch_size;
  /// Compilation policy used when preparing the native model.
  CompilationMode compilation_mode;
  /// Compute dtype policy for native forward execution.
  ComputePrecision precision;
  /// Optional selection algorithm for postprocessing model outputs.
  std::optional<PostprocessSelectionMethod> selection_method{};
};

/// Owns native execution state and must be installed in its stream owner before loading weights or
/// cloning device state.
class NativeInferenceLane final {
public:
  /// Binds device, borrowed stream, registration and admission resources before model
  /// initialization.
  NativeInferenceLane(int device, ml::runtime::BorrowedCommandStream,
                      std::shared_ptr<frameworks::gpu::TerminalCudaRetirementOwner>,
                      frameworks::gpu::PinnedHostBuffer::Operations,
                      std::shared_ptr<const ClassArtifactAdmission>);
  /// Drops lane state without performing the explicit stream settlement required before
  /// destruction.
  ~NativeInferenceLane();
  /// Loads verified weights and prepares model, capacity and postprocessing on the selected device.
  void Initialize(const std::filesystem::path& weights, const ModelArtifactRequest&,
                  NativeInferenceOptions, std::stop_token);
  /// Creates lane-local execution state from an initialized native lane.
  void Clone(const NativeInferenceLane&);
  /// Borrows the resolved native model artifacts.
  [[nodiscard]] const ResolvedModelArtifacts& artifacts() const noexcept;
  /// Returns the shared weight and descriptor admission proof.
  [[nodiscard]] const std::shared_ptr<const ClassArtifactAdmission>& class_artifact()
      const noexcept;
  /// Borrows the mapping used to translate model output columns.
  [[nodiscard]] const std::shared_ptr<const ResolvedClassLayout>& class_layout() const noexcept;
  /// Returns the maximum annotation storage required per image.
  [[nodiscard]] ml::runtime::AnalysisOutputCapacity analysis_capacity() const noexcept;
  /// Returns the configured or model-default candidate budget before clipping to available class
  /// and query pairs.
  [[nodiscard]] std::size_t candidate_count() const noexcept;
  /// Reports the resolved execution precision, with BF16 autocast accepting normalized float input.
  [[nodiscard]] c10::ScalarType input_type() const noexcept;
  /// Enqueues native inference on the borrowed stream, requiring an annotation per image and a
  /// matching selection span when deferring mask delivery.
  void Run(const at::Tensor&, std::span<ml::runtime::AnalysisAnnotationStorage>,
           std::span<PostprocessedSelection>, bool include_masks, float threshold,
           ml::runtime::DetectorExecution* timing = nullptr);
  /// Selects the lane device, synchronizes its stream and releases counts and model storage,
  /// reporting errors without throwing.
  [[nodiscard]] ml::runtime::RuntimeStatus Close() noexcept;

private:
  struct State;
  /// Exclusive execution and storage state installed before any device work.
  std::unique_ptr<State> state_;
};
}  // namespace mmltk::backend::models::rfdetr
