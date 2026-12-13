#pragma once
#include <ATen/core/ATen_fwd.h>
#include <c10/core/ScalarType.h>
#include <cstddef>
#include <filesystem>
#include <memory>
#include <span>
#include <stop_token>
#include "src/backend/ml/runtime/analysis_storage.h"
#include "src/backend/ml/runtime/backend_factory.h"
#include "src/backend/models/rfdetr/contract/model_config.h"
#include "src/backend/models/rfdetr/contract/precision.h"
#include "src/backend/models/rfdetr/contract/postprocess_selection.h"
#include <optional>
#include "src/frameworks/gpu/memory/pinned_host_buffer.h"
namespace mmltk::backend::models::rfdetr {
class ClassArtifactAdmission;
class ResolvedClassLayout;
struct ModelArtifactRequest;
struct PostprocessedSelection;
struct ResolvedModelArtifacts;
struct NativeInferenceOptions {
 std::size_t maximum_detections;
 std::size_t batch_size;
 CompilationMode compilation_mode;
 ComputePrecision precision;
 std::optional<PostprocessSelectionMethod> selection_method{};
};
// Install the lane in its stream owner before loading weights or cloning device state.
class NativeInferenceLane final {
public:
 NativeInferenceLane(int device, ml::runtime::BorrowedCommandStream, std::shared_ptr<frameworks::gpu::TerminalCudaRetirementOwner>, frameworks::gpu::PinnedHostBuffer::Operations,
  std::shared_ptr<const ClassArtifactAdmission>);
 ~NativeInferenceLane();
 void Initialize(const std::filesystem::path& weights, const ModelArtifactRequest&, NativeInferenceOptions, std::stop_token);
 void Clone(const NativeInferenceLane&);
 [[nodiscard]] const ResolvedModelArtifacts& artifacts() const noexcept;
 [[nodiscard]] const std::shared_ptr<const ClassArtifactAdmission>& class_artifact() const noexcept;
 [[nodiscard]] const std::shared_ptr<const ResolvedClassLayout>& class_layout() const noexcept;
 [[nodiscard]] ml::runtime::AnalysisOutputCapacity analysis_capacity() const noexcept;
 [[nodiscard]] std::size_t candidate_count() const noexcept;
 [[nodiscard]] c10::ScalarType input_type() const noexcept;
 void Run(
  const at::Tensor&, std::span<ml::runtime::AnalysisAnnotationStorage>, std::span<PostprocessedSelection>, bool include_masks, float threshold, ml::runtime::DetectorExecution* timing = nullptr);
 [[nodiscard]] ml::runtime::RuntimeStatus Close() noexcept;

private:
 struct State;
 std::unique_ptr<State> state_;
};
}  // namespace mmltk::backend::models::rfdetr
