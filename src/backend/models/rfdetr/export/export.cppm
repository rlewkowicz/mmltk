module;
#include <cstdint>
#include "backend/models/rfdetr/core/model_info.h"
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>
#include <memory>
#include <stop_token>
#include <span>
#include <string_view>
#include "backend/ml/runtime/analysis_provider.h"
#include "backend/ml/runtime/backend_factory.h"
#include "backend/ml/runtime/tensorrt_runtime.h"
#include "backend/models/rfdetr/contract/workflow_requests.h"
#include "backend/models/rfdetr/core/class_layout.h"
#include "backend/models/rfdetr/core/class_artifact.h"
#include "backend/models/rfdetr/core/artifact_publication.h"
#include "backend/models/rfdetr/core/model_fwd.h"
/// Exports RF-DETR ONNX inspection, preparation, publication and TensorRT compilation interfaces.
export module mmltk.backend.models.rfdetr.model_export;

namespace mmltk::backend::models::rfdetr {
/// Writes serialized ONNX data with the resolved class layout and output contract.
void write_onnx_model_bytes(std::string_view serialized_model,
                            const std::filesystem::path& output_path,
                            const ModelClassLayout& layout, const RfdetrOutputContract& contract);
}  // namespace mmltk::backend::models::rfdetr

export namespace mmltk::backend::models::rfdetr {
/// Status type returned when retiring export session resources.
using ModelExportStatus = std::int32_t;
/// Indicates successful export session retirement.
inline constexpr ModelExportStatus kModelExportSuccess = 0;

/// Supplies profile, tracing and calibration context beyond the deployment recipe.
struct DeploymentGraphOptions {
  /// Preferred execution batch for an as-supplied dynamic graph.
  int optimum = 1;
  /// Upper batch bound for an as-supplied dynamic graph.
  int maximum = 0;
  /// Requests ONNX checking and shape inference during preparation.
  bool simplify = false;
  /// Retains proof of the original weights when the graph comes from tracing.
  std::shared_ptr<const ClassArtifactAdmission> trace_source{};
  /// Dataset split available for resolving a training-based calibration request.
  std::filesystem::path selected_training_split{};
  /// Optional CUDA device selected for measurement.
  std::optional<int> calibration_device{};
  /// Borrowed command stream associated with calibration admission.
  ml::runtime::BorrowedCommandStream calibration_stream{};
};

/// Freezes one worker's deployment selection and reuses a verified graph payload for publication
/// and compilation.
class DeploymentGraph final {
public:
  /// Admits an ONNX source and its evidence with an optional precision build request.
  DeploymentGraph(const std::filesystem::path& path, ArtifactEvidence selection,
                  std::optional<DeploymentBuild> build, std::stop_token stop = {},
                  DeploymentGraphOptions options = {});
  /// Constructs a deployment selection from a workflow request, tracing admitted native weights
  /// when required.
  [[nodiscard]] static std::unique_ptr<DeploymentGraph> FromModel(
      const ExportOnnxRequest&, ArtifactEvidence, ml::runtime::BorrowedCommandStream,
      std::stop_token, const std::filesystem::path& selected_training_split = {});
  /// Releases the pinned graph, source evidence and calibration resources.
  ~DeploymentGraph();
  /// Prevents duplicating preparation and publication ownership.
  DeploymentGraph(const DeploymentGraph&) = delete;
  /// Disallows replacing an active deployment selection by copying another.
  DeploymentGraph& operator=(const DeploymentGraph&) = delete;
  /// Returns a cached or freshly computed identity after checking source stability and
  /// cancellation.
  [[nodiscard]] std::string identity(std::stop_token stop);
  /// Checks executable engine bindings and fixed square spatial dimensions matching any nonzero
  /// requested resolution.
  void RequireEngineResolution(int resolution) const;
  /// Revalidates named sources, active calibration admission and prepared graph state.
  void RequireUnchanged(std::stop_token stop) const;
  /// Borrows the retained source proof and verification callbacks.
  [[nodiscard]] const ArtifactEvidence& SourceEvidence() const;
  /// Checks output and timing cache paths against protected graph, calibration and additional input
  /// paths.
  void RequireDestinations(std::span<const std::filesystem::path> outputs,
                           const ml::runtime::TensorRtTimingCache& timing_cache = {},
                           std::span<const std::filesystem::path> extra_inputs = {}) const;
  /// Returns prepared metadata or throws if preparation has not completed.
  [[nodiscard]] const ModelInfo& prepared_model() const;
  /// Prepares and installs the ONNX bundle with optional destination evidence, verification and
  /// installed-bundle capture.
  void Publish(const std::filesystem::path& destination, int device,
               ml::runtime::BorrowedCommandStream stream, std::stop_token stop,
               const std::function<void()>& verify = {},
               std::optional<ArtifactDestination> observed = {},
               ClassArtifactPublication::InstalledBundle* installed = nullptr);
  /// Builds a TensorRT backend on a valid borrowed stream, optionally checks it with the caller and
  /// publishes only when a destination is supplied.
  [[nodiscard]] std::shared_ptr<ml::runtime::RuntimeBackend> Compile(
      const std::filesystem::path& destination, int device,
      ml::runtime::BorrowedCommandStream stream, int resolution,
      const ml::runtime::TensorRtTimingCache& timing_cache, std::stop_token stop,
      const std::function<void(const std::filesystem::path&)>& published = {},
      const std::function<void(const std::shared_ptr<ml::runtime::RuntimeBackend>&,
                               const ModelInfo&)>& accept = {},
      const std::function<void()>& verify = {}, std::optional<ArtifactDestination> observed = {},
      std::shared_ptr<const ClassArtifactAdmission>* installed = nullptr);

private:
  /// Materializes and pins the verified graph payload for the selected execution device.
  void Prepare(int device, ml::runtime::BorrowedCommandStream stream, std::stop_token stop);
  struct State;
  /// Sole owner of the selected deployment and its preparation cache.
  std::unique_ptr<State> state_;
};

/// Builds a TensorRT engine from the request using the workflow's execution resources.
void build_tensorrt_engine(const BuildEngineRequest& request);
/// Builds and closes the engine on a borrowed stream, returning quietly on requested cancellation
/// and notifying the caller after publication.
void build_tensorrt_engine(const BuildEngineRequest& request,
                           ml::runtime::BorrowedCommandStream stream,
                           std::shared_ptr<const ClassArtifactAdmission> admission = {},
                           std::stop_token stop = {},
                           const std::function<void(const std::filesystem::path&)>& published = {});

/// Retains native export resources through execution and explicit retirement.
class ExportOnnxSession final {
public:
  /// Creates an export session with an initially successful close status.
  ExportOnnxSession();
  /// Retires remaining session resources on scope exit.
  ~ExportOnnxSession();
  /// Prevents duplicate retirement of the same export session.
  ExportOnnxSession(const ExportOnnxSession&) = delete;
  /// Disallows overwriting active export state through copying.
  ExportOnnxSession& operator=(const ExportOnnxSession&) = delete;
  /// Runs on a valid borrowed stream, closing resources on cancellation or failure and rejecting
  /// reuse after a terminal close error.
  void Run(const ExportOnnxRequest& request,
           mmltk::backend::ml::runtime::BorrowedCommandStream command_stream,
           std::stop_token stop = {},
           const std::function<void(const std::filesystem::path&)>& published = {},
           std::shared_ptr<const ClassArtifactAdmission> admission = {});
  /// Settles session resources without throwing and permanently closes the session on a cleanup
  /// failure, retaining that status.
  [[nodiscard]] ModelExportStatus Close() noexcept;

private:
  struct State;
  /// Shared execution resources kept alive until retirement completes.
  std::shared_ptr<State> state_;
  /// Stored retirement result available to repeated close calls.
  ModelExportStatus close_status_ = kModelExportSuccess;
};

/// Exports the requested artifact through a managed native session.
void export_onnx(const ExportOnnxRequest& request);
/// Exports an existing native RF-DETR model according to the supplied request.
void export_onnx(NativeRfDetrModel& model, const ExportOnnxRequest& request);
/// Reads model metadata and resolves supplied output roles or an explicit output contract.
ModelInfo load_onnx_model_info(const std::filesystem::path& model_path,
                               std::span<const RfdetrNamedOutputRole> roles = {},
                               std::optional<RfdetrOutputContract> contract = {});

/// Pairs inspected ONNX metadata with verified source evidence and optional parser bytes.
struct InspectedOnnxArtifact {
  /// Retained serialized graph for consumers requiring in-memory parsing.
  std::shared_ptr<const std::string> parser_input;
  /// Resolved input, output and class information from inspection.
  ModelInfo model;
  /// Proof used to revalidate inspected artifact sources.
  ArtifactEvidence evidence;
};

/// Inspects admitted ONNX input and optionally retains serialized parser data for downstream use.
[[nodiscard]] InspectedOnnxArtifact inspect_onnx_artifact(
    std::shared_ptr<const ClassArtifactAdmission>, std::stop_token = {},
    bool retain_parser_input = false);
/// Checks and infers ONNX shapes before republishing the file in place with unchanged class, output
/// and deployment metadata.
void simplify_onnx_model_file(const std::filesystem::path& model_path, std::stop_token stop = {});
}  // namespace mmltk::backend::models::rfdetr
