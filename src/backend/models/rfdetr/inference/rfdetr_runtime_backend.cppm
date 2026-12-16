module;
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <functional>
#include <memory>
#include "src/frameworks/gpu/memory/pinned_host_buffer.h"
#include <optional>
#include <span>
#include <stop_token>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>
#include "src/backend/ml/runtime/analysis_storage.h"
#include "src/backend/ml/runtime/analysis_capture.h"
#include "src/backend/ml/runtime/detector_execution.h"
#include "src/backend/ml/runtime/backend_factory.h"
#include "src/backend/ml/runtime/tensorrt_runtime.h"
#include "src/backend/models/rfdetr/contract/artifacts.h"
#include "src/backend/models/rfdetr/contract/postprocess_selection.h"
#include "src/backend/models/rfdetr/contract/workflow_requests.h"
#include "src/backend/models/rfdetr/core/model_info.h"
#include "src/backend/models/rfdetr/core/class_artifact.h"
#include "src/backend/models/rfdetr/core/artifact_publication.h"
export module mmltk.backend.models.rfdetr.inference.runtime_backend;
export namespace mmltk::backend::models::rfdetr {
[[nodiscard]] mmltk::backend::ml::runtime::RuntimeStatus rfdetr_physical_failure(const std::exception_ptr&) noexcept;
// Artifact IO admission failed before a runtime lane or model GPU storage exists.
class RfdetrArtifactAdmissionFailure final : public std::runtime_error {
public:
 using std::runtime_error::runtime_error;
};
class RfdetrArtifactAdmissionCancelled final : public ArtifactPublicationCancelled {};
struct RfdetrRuntimeLaneOptions final {
 std::int32_t device = 0;
 mmltk::backend::ml::runtime::BorrowedCommandStream command_stream{};
 std::uint32_t static_resolution = 0U;
 std::size_t maximum_detections = 500U;
 std::filesystem::path save_compiled_model_path{};
 ComputePrecision native_precision = ComputePrecision::Float16;
 std::optional<PostprocessSelectionMethod> selection_method{};
 std::stop_token stop{};
 std::function<void(const std::filesystem::path&)> artifact_published{};
 std::shared_ptr<mmltk::frameworks::gpu::TerminalCudaRetirementOwner> retirement{};
 mmltk::frameworks::gpu::PinnedHostBuffer::Operations registered_host_operations{};
 // Number of independently retained result graphs on this lane.
 std::size_t retained_count_slots{};
};
struct ResolvedInferenceArtifact final {
 InferenceArtifactKind kind = InferenceArtifactKind::Weights;
 [[nodiscard]] std::string_view backend_name() const { return inference_backend_spelling(kind); }
 std::filesystem::path path;
 std::optional<InferenceArtifactKind> build_source{};
 [[nodiscard]] InferenceArtifactKind input_kind() const noexcept { return build_source.value_or(kind); }
 ArtifactEvidence selection;
 std::optional<DeploymentBuild> deployment{};
};
[[nodiscard]] ResolvedInferenceArtifact resolve_inference_artifact(
 const ModelArtifactRequest& artifacts, std::optional<InferenceArtifactKind> backend, std::optional<DeploymentBuild> deployment = {}, ArtifactEvidence selection = {});
struct RfdetrRuntimeBackendOptions final {
 ModelArtifactRequest artifacts{};
 std::optional<InferenceArtifactKind> backend{};
 std::optional<DeploymentBuild> deployment{};
 ArtifactEvidence selection{};
 RfdetrRuntimeLaneOptions lane{};
 [[nodiscard]] ResolvedInferenceArtifact Resolve() const;
};
[[nodiscard]] ModelArtifactRequest select_inference_artifact(const ModelArtifactRequest& artifacts, const ResolvedInferenceArtifact& resolved);
[[nodiscard]] ResolvedModelArtifacts describe_inference_artifact(const ModelArtifactRequest& request, const ResolvedInferenceArtifact& artifact, std::uint32_t resolution, std::stop_token stop = {});
// Selected queries retain deferred model-resolution masks and selected joint packets.
// The custody handle keeps their exact allocations across subsequent lane submissions.
struct RfdetrOutputSelection final {
 mmltk::backend::ml::runtime::RuntimeTensorBuffer query_indices;
 std::optional<mmltk::backend::ml::runtime::RuntimeTensorBuffer> mask_logits{};
 std::optional<mmltk::backend::ml::runtime::RuntimeTensorBuffer> keypoints{};
 std::optional<mmltk::backend::ml::runtime::RuntimeTensorBuffer> keypoint_counts{};
 std::shared_ptr<void> custody{};
};
class RfdetrRuntimeBackend final {
public:
 ~RfdetrRuntimeBackend();
 RfdetrRuntimeBackend(const RfdetrRuntimeBackend&) = delete;
 RfdetrRuntimeBackend& operator=(const RfdetrRuntimeBackend&) = delete;
 RfdetrRuntimeBackend(RfdetrRuntimeBackend&&) noexcept;
 RfdetrRuntimeBackend& operator=(RfdetrRuntimeBackend&&) noexcept;
 [[nodiscard]] std::string_view backend_name() const;
 void RequireSourcesUnchanged(std::stop_token) const;
 [[nodiscard]] bool sources_match(std::stop_token) const;
 [[nodiscard]] const std::optional<DeploymentArtifactFact>& deployment() const noexcept;
 [[nodiscard]] std::string artifact_sha256() const;
 [[nodiscard]] const std::shared_ptr<const ClassArtifactAdmission>& class_artifact() const noexcept;
 [[nodiscard]] std::uint32_t static_resolution() const noexcept;
 [[nodiscard]] std::int32_t device() const noexcept;
 [[nodiscard]] std::uintptr_t stream() const noexcept;
 [[nodiscard]] mmltk::backend::ml::runtime::AnalysisOutputCapacity analysis_capacity() const noexcept;
 [[nodiscard]] bool has_masks() const noexcept;
 [[nodiscard]] const RfdetrOutputContract& output_contract() const noexcept;
 [[nodiscard]] const std::shared_ptr<const ResolvedClassLayout>& class_layout() const noexcept;
 [[nodiscard]] const mmltk::backend::ml::runtime::RuntimeShape& logits_shape() const noexcept;
 [[nodiscard]] mmltk::backend::ml::runtime::RuntimeElementType input_element_type() const noexcept;
 [[nodiscard]] const mmltk::backend::ml::runtime::RuntimeModelInfo& model_info() const noexcept;
 // The initialized input belongs to the lane's caller through this private forward's receipt.
 [[nodiscard]] mmltk::backend::ml::runtime::RuntimeSubmission Prime(const mmltk::backend::ml::runtime::RuntimeTensorBuffer& input);
 // Mask capacity does not imply demand; availability belongs to each produced result.
 [[nodiscard]] mmltk::backend::ml::runtime::RuntimeSubmission Run(const mmltk::backend::ml::runtime::RuntimeTensorBuffer& input,
  std::span<mmltk::backend::ml::runtime::AnalysisAnnotationStorage> annotations, std::span<RfdetrOutputSelection> selections = {}, bool include_masks = false, float confidence_threshold = 0.0F,
  mmltk::backend::ml::runtime::DetectorExecution* timing = nullptr);
 [[nodiscard]] mmltk::backend::ml::runtime::CapturedAnalysis Capture(
  const mmltk::backend::ml::runtime::RuntimeTensorBuffer& input, mmltk::backend::ml::runtime::AnalysisAnnotationStorage output, float confidence_threshold);
 void ReleaseAfterCompletion(mmltk::backend::ml::runtime::RuntimeSubmission&& submission);
 [[nodiscard]] mmltk::backend::ml::runtime::RuntimeStatus Close() noexcept;
 [[nodiscard]] std::span<const RfdetrNamedOutputRole> output_roles() const noexcept;
 [[nodiscard]] std::shared_ptr<RfdetrRuntimeBackend> MakeLane(
  mmltk::backend::ml::runtime::BorrowedCommandStream command_stream, std::shared_ptr<mmltk::frameworks::gpu::TerminalCudaRetirementOwner> retirement = {}, std::stop_token stop = {}) const;

private:
 struct Installation;
 struct State;
 [[nodiscard]] mmltk::backend::ml::runtime::RuntimeSubmission Submit(const mmltk::backend::ml::runtime::RuntimeTensorBuffer& input,
  std::span<mmltk::backend::ml::runtime::AnalysisAnnotationStorage> annotations, std::span<RfdetrOutputSelection> selections, bool include_masks, float confidence_threshold,
  mmltk::backend::ml::runtime::RuntimeExecutionPurpose purpose, mmltk::backend::ml::runtime::DetectorExecution* timing = nullptr, mmltk::backend::ml::runtime::CapturedAnalysis* capture = nullptr);
 explicit RfdetrRuntimeBackend(std::shared_ptr<mmltk::backend::ml::runtime::RuntimeBackend> lane, std::shared_ptr<const Installation> installation, std::uint32_t static_resolution,
  std::size_t maximum_detections, std::shared_ptr<const ResolvedClassLayout> layout, RfdetrOutputContract output_contract, std::vector<RfdetrNamedOutputRole> output_roles,
  std::shared_ptr<mmltk::frameworks::gpu::TerminalCudaRetirementOwner> retirement, mmltk::frameworks::gpu::PinnedHostBuffer::Operations operations);
 std::shared_ptr<mmltk::backend::ml::runtime::RuntimeBackend> lane_;
 std::uint32_t static_resolution_ = 0U;
 std::size_t maximum_detections_ = 0U;
 std::shared_ptr<State> state_;
 friend std::shared_ptr<RfdetrRuntimeBackend> install_rfdetr_runtime_backend(const ResolvedInferenceArtifact&, const ModelArtifactRequest&, const RfdetrRuntimeLaneOptions&);
};
[[nodiscard]] std::shared_ptr<RfdetrRuntimeBackend> install_rfdetr_runtime_backend(const ResolvedInferenceArtifact&, const ModelArtifactRequest&, const RfdetrRuntimeLaneOptions&);
[[nodiscard]] std::shared_ptr<RfdetrRuntimeBackend> make_rfdetr_runtime_backend(const RfdetrRuntimeBackendOptions& options);
[[nodiscard]] std::vector<std::shared_ptr<RfdetrRuntimeBackend>> make_rfdetr_runtime_backend_lanes(
 const RfdetrRuntimeBackendOptions& options, std::span<const mmltk::backend::ml::runtime::BorrowedCommandStream> streams);
[[nodiscard]] ModelInfo inspect_tensorrt_model(const ModelArtifactRequest& artifacts, int device_id, std::stop_token stop = {}, std::shared_ptr<const ClassArtifactAdmission> admission = {});
}  // namespace mmltk::backend::models::rfdetr
