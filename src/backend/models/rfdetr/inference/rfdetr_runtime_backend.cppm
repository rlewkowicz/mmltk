module;
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <functional>
#include <memory>
#include "frameworks/gpu/memory/pinned_host_buffer.h"
#include <optional>
#include <span>
#include <stop_token>
#include <stdexcept>
#include <string>
#include <string_view>
#include "backend/ml/runtime/analysis_storage.h"
#include "backend/ml/runtime/analysis_capture.h"
#include "backend/ml/runtime/detector_execution.h"
#include "backend/ml/runtime/backend_factory.h"
#include "frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include "backend/models/rfdetr/contract/artifacts.h"
#include "backend/models/rfdetr/contract/postprocess_selection.h"
#include "backend/models/rfdetr/contract/workflow_requests.h"
#include "backend/models/rfdetr/core/model_info.h"
#include "backend/models/rfdetr/core/class_artifact.h"
#include "backend/models/rfdetr/core/artifact_publication.h"
/// Exports RF-DETR artifact selection, runtime installation and asynchronous inference lanes.
export module mmltk.backend.models.rfdetr.inference.runtime_backend;

export namespace mmltk::backend::models::rfdetr {
/// Extracts a physical status from accelerator or runtime exceptions without throwing.
[[nodiscard]] mmltk::backend::ml::runtime::RuntimeStatus rfdetr_physical_failure(
    const std::exception_ptr&) noexcept;

/// Reports source admission failure before runtime lane or GPU model allocation.
class RfdetrArtifactAdmissionFailure final : public std::runtime_error {
public:
  /// Accepts the diagnostic describing the failed artifact read or admission.
  using std::runtime_error::runtime_error;
};

/// Distinguishes interrupted source admission from other publication failures.
class RfdetrArtifactAdmissionCancelled final : public ArtifactPublicationCancelled {};

/// Binds a runtime lane to its device, stream, output policy and resource owners.
struct RfdetrRuntimeLaneOptions final {
  /// CUDA ordinal selected for model loading and execution.
  std::int32_t device = 0;
  /// Borrowed stream on which lane operations are ordered.
  mmltk::backend::ml::runtime::BorrowedCommandStream command_stream{};
  /// Requested input edge in pixels, with zero accepting any statically square model resolution.
  std::uint32_t static_resolution = 0U;
  /// Per-image candidate budget, requiring a positive signed 32-bit count for deployed inference.
  std::size_t maximum_detections = 500U;
  /// Optional engine destination accepted only when compiling a new TensorRT engine from a graph.
  std::filesystem::path save_compiled_model_path{};
  /// Numerical mode used when native execution is selected.
  ComputePrecision native_precision = ComputePrecision::Float16;
  /// Optional postprocessing method overriding automatic selection.
  std::optional<PostprocessSelectionMethod> selection_method{};
  /// Cancellation observed during artifact preparation and lane creation.
  std::stop_token stop{};
  /// Receives the path after a requested artifact is published.
  std::function<void(const std::filesystem::path&)> artifact_published{};
  /// Owner for resources retained after terminal CUDA failure.
  std::shared_ptr<mmltk::frameworks::gpu::TerminalCudaRetirementOwner> retirement{};
  /// Host memory registration operations used for scalar result storage.
  mmltk::frameworks::gpu::PinnedHostBuffer::Operations registered_host_operations{};
  /// Number of independently retained result graphs supported by this lane.
  std::size_t retained_count_slots{};
};

/// Records both the selected execution representation and the input used to construct it.
struct ResolvedInferenceArtifact final {
  /// Backend representation requested for inference.
  InferenceArtifactKind kind = InferenceArtifactKind::Weights;

  /// Returns the stable execution backend spelling.
  [[nodiscard]] std::string_view backend_name() const { return inference_backend_spelling(kind); }

  /// Selected artifact or build source path.
  std::filesystem::path path;
  /// Original input representation when deployment requires conversion.
  std::optional<InferenceArtifactKind> build_source{};

  /// Returns the build source kind when present, otherwise the execution kind.
  [[nodiscard]] InferenceArtifactKind input_kind() const noexcept {
    return build_source.value_or(kind);
  }

  /// Proof connecting the selected path to previously admitted data.
  ArtifactEvidence selection;
  /// Optional precision build to apply before execution.
  std::optional<DeploymentBuild> deployment{};
};

/// Selects an absolute input path for the requested backend, defaulting to the sole input kind or
/// TensorRT for deployment builds.
[[nodiscard]] ResolvedInferenceArtifact resolve_inference_artifact(
    const ModelArtifactRequest& artifacts, std::optional<InferenceArtifactKind> backend,
    std::optional<DeploymentBuild> deployment = {}, ArtifactEvidence selection = {});

/// Collects source selection and execution policy for installing an inference lane.
struct RfdetrRuntimeBackendOptions final {
  /// Model file candidates and descriptor settings supplied by the caller.
  ModelArtifactRequest artifacts{};
  /// Explicit execution representation when automatic selection is disabled.
  std::optional<InferenceArtifactKind> backend{};
  /// Optional transformation requested for the selected artifact.
  std::optional<DeploymentBuild> deployment{};
  /// Previously captured source proof for admission checks.
  ArtifactEvidence selection{};
  /// Device and execution settings used after resolving the source.
  RfdetrRuntimeLaneOptions lane{};
  /// Resolves the requested backend and deployment, rejecting admission first if cancellation was
  /// requested.
  [[nodiscard]] ResolvedInferenceArtifact Resolve() const;
};

/// Projects the selected input into a model request for the chosen artifact kind.
[[nodiscard]] ModelArtifactRequest select_inference_artifact(
    const ModelArtifactRequest& artifacts, const ResolvedInferenceArtifact& resolved);
/// Resolves native weights or derives a runtime configuration from the explicit or inferred preset
/// and supplied resolution before installation.
[[nodiscard]] ResolvedModelArtifacts describe_inference_artifact(
    const ModelArtifactRequest& request, const ResolvedInferenceArtifact& artifact,
    std::uint32_t resolution, std::stop_token stop = {});

/// Retains selected query references and optional model-resolution products across later
/// submissions.
struct RfdetrOutputSelection final {
  /// Device buffer of source query positions for selected detections.
  mmltk::backend::ml::runtime::RuntimeTensorBuffer query_indices;
  /// Optional deferred mask values at model resolution.
  std::optional<mmltk::backend::ml::runtime::RuntimeTensorBuffer> mask_logits{};
  /// Optional selected joint packets.
  std::optional<mmltk::backend::ml::runtime::RuntimeTensorBuffer> keypoints{};
  /// Number of active joints in each selected packet.
  std::optional<mmltk::backend::ml::runtime::RuntimeTensorBuffer> keypoint_counts{};
  /// Keeps the exact referenced result allocations alive during deferred use.
  std::shared_ptr<void> custody{};
};

/// Owns one stream-bound RF-DETR runtime lane with verified model bindings and result storage.
class RfdetrRuntimeBackend final {
public:
  /// Drops the lane and workspace references after the owner has explicitly closed execution.
  ~RfdetrRuntimeBackend();
  /// Prevents duplicate ownership of the same mutable runtime bindings.
  RfdetrRuntimeBackend(const RfdetrRuntimeBackend&) = delete;
  /// Prohibits copying over a live execution lane.
  RfdetrRuntimeBackend& operator=(const RfdetrRuntimeBackend&) = delete;
  /// Transfers the installed lane and its result state.
  RfdetrRuntimeBackend(RfdetrRuntimeBackend&&) noexcept;
  /// Moves execution ownership into the destination backend.
  RfdetrRuntimeBackend& operator=(RfdetrRuntimeBackend&&) noexcept;
  /// Returns the installed runtime provider's identifying name.
  [[nodiscard]] std::string_view backend_name() const;
  /// Throws on changed source evidence or cancellation.
  void RequireSourcesUnchanged(std::stop_token) const;
  /// Checks whether current sources remain compatible with this installation.
  [[nodiscard]] bool sources_match(std::stop_token) const;
  /// Borrows the optional deployment metadata associated with the loaded model.
  [[nodiscard]] const std::optional<DeploymentArtifactFact>& deployment() const noexcept;
  /// Returns the admitted artifact content digest as text.
  [[nodiscard]] std::string artifact_sha256() const;
  /// Fills class layout, digest, deployment and resolved tensor dimensions while preserving the
  /// requested input and preset cap.
  void CompleteArtifacts(ResolvedModelArtifacts&) const;
  /// Returns the shared admission proof for model and class metadata.
  [[nodiscard]] const std::shared_ptr<const ClassArtifactAdmission>& class_artifact()
      const noexcept;
  /// Returns the square model input size in pixels.
  [[nodiscard]] std::uint32_t static_resolution() const noexcept;
  /// Returns the CUDA ordinal bound to this lane.
  [[nodiscard]] std::int32_t device() const noexcept;
  /// Returns the native handle of the lane's borrowed execution stream.
  [[nodiscard]] std::uintptr_t stream() const noexcept;
  /// Reports admitted result capacities for caller buffer preparation.
  [[nodiscard]] mmltk::backend::ml::runtime::AnalysisOutputCapacity analysis_capacity()
      const noexcept;
  /// Indicates whether the model exposes a mask head, independently of current demand.
  [[nodiscard]] bool has_masks() const noexcept;
  /// Borrows the verified contract for executable output tensors.
  [[nodiscard]] const RfdetrOutputContract& output_contract() const noexcept;
  /// Returns the shared mapping of output slots to classes.
  [[nodiscard]] const std::shared_ptr<const ResolvedClassLayout>& class_layout() const noexcept;
  /// Borrows the runtime dimensions of the resolved logits head.
  [[nodiscard]] const mmltk::backend::ml::runtime::RuntimeShape& logits_shape() const noexcept;
  /// Reports the scalar representation required by the runtime input binding.
  [[nodiscard]] mmltk::backend::ml::runtime::RuntimeElementType input_element_type() const noexcept;
  /// Borrows the runtime's complete input and output description.
  [[nodiscard]] const mmltk::backend::ml::runtime::RuntimeModelInfo& model_info() const noexcept;
  /// Submits a private warm-up forward whose initialized input the caller must retain through
  /// completion.
  [[nodiscard]] mmltk::backend::ml::runtime::RuntimeSubmission Prime(
      const mmltk::backend::ml::runtime::RuntimeTensorBuffer& input);
  /// Requires one annotation and any requested selection per batch row and a threshold from zero to
  /// one, with mask availability determined per result by explicit demand.
  [[nodiscard]] mmltk::backend::ml::runtime::RuntimeSubmission Run(
      const mmltk::backend::ml::runtime::RuntimeTensorBuffer& input,
      std::span<mmltk::backend::ml::runtime::AnalysisAnnotationStorage> annotations,
      std::span<RfdetrOutputSelection> selections = {}, bool include_masks = false,
      float confidence_threshold = 0.0F,
      mmltk::backend::ml::runtime::DetectorExecution* timing = nullptr);
  /// Warms an exclusive one-image output slot and captures TensorRT inference and selection,
  /// reporting a refusal for unsupported capture and propagating settlement failures.
  [[nodiscard]] mmltk::backend::ml::runtime::CapturedAnalysis Capture(
      const mmltk::backend::ml::runtime::RuntimeTensorBuffer& input,
      mmltk::backend::ml::runtime::AnalysisAnnotationStorage output, float confidence_threshold);
  /// Observes completion for the lane’s active receipt, rejecting stale or foreign submissions and
  /// reporting physical failures.
  void ReleaseAfterCompletion(mmltk::backend::ml::runtime::RuntimeSubmission&& submission);
  /// Observes and clears a pending receipt on success, doing nothing for an empty slot.
  void ReleaseAfterCompletion(
      std::optional<mmltk::backend::ml::runtime::RuntimeSubmission>& pending);
  /// Retires runtime and lane-owned resources and returns the physical status without throwing.
  [[nodiscard]] mmltk::backend::ml::runtime::RuntimeStatus Close() noexcept;
  /// Borrows the model's named output associations.
  [[nodiscard]] std::span<const RfdetrNamedOutputRole> output_roles() const noexcept;
  /// Creates a sibling execution lane on another borrowed stream using the installed source proof.
  [[nodiscard]] std::shared_ptr<RfdetrRuntimeBackend> MakeLane(
      mmltk::backend::ml::runtime::BorrowedCommandStream command_stream,
      std::shared_ptr<mmltk::frameworks::gpu::TerminalCudaRetirementOwner> retirement = {},
      std::stop_token stop = {}) const;

private:
  struct Installation;
  struct State;
  /// Binds buffers and dispatches execution for the selected purpose, optionally retaining capture
  /// or timing information.
  [[nodiscard]] mmltk::backend::ml::runtime::RuntimeSubmission Submit(
      const mmltk::backend::ml::runtime::RuntimeTensorBuffer& input,
      std::span<mmltk::backend::ml::runtime::AnalysisAnnotationStorage> annotations,
      std::span<RfdetrOutputSelection> selections, bool include_masks, float confidence_threshold,
      mmltk::backend::ml::runtime::RuntimeExecutionPurpose purpose,
      mmltk::backend::ml::runtime::DetectorExecution* timing = nullptr,
      mmltk::backend::ml::runtime::CapturedAnalysis* capture = nullptr);
  /// Installs an admitted execution lane with verified class layout and per-lane result policy.
  explicit RfdetrRuntimeBackend(
      std::shared_ptr<mmltk::backend::ml::runtime::RuntimeBackend> lane,
      std::shared_ptr<const Installation> installation, std::uint32_t static_resolution,
      std::size_t maximum_detections, std::shared_ptr<const ResolvedClassLayout> layout,
      const ModelInfo& bindings,
      std::shared_ptr<mmltk::frameworks::gpu::TerminalCudaRetirementOwner> retirement,
      mmltk::frameworks::gpu::PinnedHostBuffer::Operations operations);
  /// Underlying runtime owning execution and completion receipts.
  std::shared_ptr<mmltk::backend::ml::runtime::RuntimeBackend> lane_;
  /// Verified square raster extent for this installed model.
  std::uint32_t static_resolution_ = 0U;
  /// Per-image candidate bound used by postprocessing.
  std::size_t maximum_detections_ = 0U;
  /// Per-lane allocation, capture and retirement state.
  std::shared_ptr<State> state_;
  friend ModelInfo inspect_tensorrt_model(const ModelArtifactRequest&, int, std::stop_token,
                                          std::shared_ptr<const ClassArtifactAdmission>);
  friend std::shared_ptr<RfdetrRuntimeBackend> install_rfdetr_runtime_backend(
      const ResolvedInferenceArtifact&, const ModelArtifactRequest&,
      const RfdetrRuntimeLaneOptions&);
};

/// Installs a resolved ONNX or TensorRT selection on a valid borrowed stream, rejecting direct
/// native weight execution.
[[nodiscard]] std::shared_ptr<RfdetrRuntimeBackend> install_rfdetr_runtime_backend(
    const ResolvedInferenceArtifact&, const ModelArtifactRequest&, const RfdetrRuntimeLaneOptions&);
/// Resolves caller options and installs a ready runtime backend.
[[nodiscard]] std::shared_ptr<RfdetrRuntimeBackend> make_rfdetr_runtime_backend(
    const RfdetrRuntimeBackendOptions& options);
/// Inspects a sole TensorRT engine on a nonnegative device ordinal and requires successful lane
/// closure before returning metadata.
[[nodiscard]] ModelInfo inspect_tensorrt_model(
    const ModelArtifactRequest& artifacts, int device_id, std::stop_token stop = {},
    std::shared_ptr<const ClassArtifactAdmission> admission = {});
}  // namespace mmltk::backend::models::rfdetr
