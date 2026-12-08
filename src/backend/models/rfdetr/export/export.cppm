module;
#include <cstdint>
#include "src/backend/models/rfdetr/core/model_info.h"
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>
#include <memory>
#include <stop_token>
#include <span>
#include <string_view>
#include "src/backend/ml/runtime/analysis_provider.h"
#include "src/backend/ml/runtime/backend_factory.h"
#include "src/backend/ml/runtime/tensorrt_runtime.h"
#include "src/backend/models/rfdetr/contract/workflow_requests.h"
#include "src/backend/models/rfdetr/core/class_layout.h"
#include "src/backend/models/rfdetr/core/class_artifact.h"
#include "src/backend/models/rfdetr/core/artifact_publication.h"
#include "src/backend/models/rfdetr/core/model_fwd.h"
export module mmltk.backend.models.rfdetr.model_export;
namespace mmltk::backend::models::rfdetr {
void write_onnx_model_bytes(std::string_view serialized_model, const std::filesystem::path& output_path, const ModelClassLayout& layout, const RfdetrOutputContract& contract);
}
export namespace mmltk::backend::models::rfdetr {
using ModelExportStatus = std::int32_t;
inline constexpr ModelExportStatus kModelExportSuccess = 0;
struct DeploymentGraphOptions {
 int optimum = 1, maximum = 0;  // As-supplied dynamic profile.
 bool simplify = false;
 std::shared_ptr<const ClassArtifactAdmission> trace_source{};
 std::filesystem::path selected_training_split;
};
// Worker-owned immutable selection. Publication and compilation consume one verified payload.
class DeploymentGraph final {
public:
 DeploymentGraph(const std::filesystem::path& path, std::shared_ptr<const ClassArtifactAdmission> admission,
                 std::optional<DeploymentBuild> build, std::stop_token stop = {}, DeploymentGraphOptions options = {});
 // Freeze one explicit workflow build, tracing an admitted weights selection when needed.
 [[nodiscard]] static std::unique_ptr<DeploymentGraph> FromModel(const ExportOnnxRequest&, ArtifactEvidence,
   ml::runtime::BorrowedCommandStream, std::stop_token, const std::filesystem::path& selected_training_split = {});
 ~DeploymentGraph();
 DeploymentGraph(const DeploymentGraph&) = delete;
 DeploymentGraph& operator=(const DeploymentGraph&) = delete;
 [[nodiscard]] std::string identity(std::stop_token stop);
 void RequireEngineResolution(int resolution) const;
 void RequireUnchanged(std::stop_token stop) const;
 [[nodiscard]] std::function<void(std::stop_token)> SourceVerifier() const;
 void RequireDestinations(std::span<const std::filesystem::path> outputs, const ml::runtime::TensorRtTimingCache& timing_cache = {},
                          std::span<const std::filesystem::path> extra_inputs = {}) const;
 std::optional<DeploymentArtifactFact> RequirePublished(const ClassArtifactAdmission&, std::stop_token) const;
 void Publish(const std::filesystem::path& destination, int device, ml::runtime::BorrowedCommandStream stream, std::stop_token stop, const std::function<void()>& verify = {},
              std::optional<ArtifactDestination> observed = {});
 [[nodiscard]] std::shared_ptr<ml::runtime::RuntimeBackend> Compile(const std::filesystem::path& destination, int device, ml::runtime::BorrowedCommandStream stream,
                   int resolution, const ml::runtime::TensorRtTimingCache& timing_cache, std::stop_token stop,
                   const std::function<void(const std::filesystem::path&)>& published = {},
                   const std::function<void(const std::shared_ptr<ml::runtime::RuntimeBackend>&, const ModelInfo&)>& accept = {},
                   const std::function<void()>& verify = {}, std::optional<ArtifactDestination> observed = {},
                   std::shared_ptr<const ClassArtifactAdmission>* installed = nullptr);
private:
 void Prepare(int device, ml::runtime::BorrowedCommandStream stream, std::stop_token stop);
 struct State;
 std::unique_ptr<State> state_;
};
void build_tensorrt_engine(const BuildEngineRequest& request);
void build_tensorrt_engine(const BuildEngineRequest& request, ml::runtime::BorrowedCommandStream stream,
 std::shared_ptr<const ClassArtifactAdmission> admission = {}, std::stop_token stop = {}, const std::function<void(const std::filesystem::path&)>& published = {});
class ExportOnnxSession final {
public:
 ExportOnnxSession();
 ~ExportOnnxSession();
 ExportOnnxSession(const ExportOnnxSession&) = delete;
 ExportOnnxSession& operator=(const ExportOnnxSession&) = delete;
 void Run(const ExportOnnxRequest& request, mmltk::backend::ml::runtime::BorrowedCommandStream command_stream, std::stop_token stop = {},
  const std::function<void(const std::filesystem::path&)>& published = {}, std::shared_ptr<const ClassArtifactAdmission> admission = {});
 [[nodiscard]] ModelExportStatus Close() noexcept;

private:
 struct State;
 std::shared_ptr<State> state_;
 ModelExportStatus close_status_ = kModelExportSuccess;
};
void export_onnx(const ExportOnnxRequest& request);
void export_onnx(NativeRfDetrModel& model, const ExportOnnxRequest& request);
ModelInfo load_onnx_model_info(const std::filesystem::path& model_path, std::span<const RfdetrNamedOutputRole> roles = {}, std::optional<RfdetrOutputContract> contract = {});
struct InspectedOnnxArtifact {
 std::shared_ptr<const std::string> parser_input;
 ModelInfo model;
 std::function<void(std::stop_token)> verify_sources;
};
[[nodiscard]] InspectedOnnxArtifact inspect_onnx_artifact(std::shared_ptr<const ClassArtifactAdmission>,std::stop_token = {},bool retain_parser_input = false);
void simplify_onnx_model_file(const std::filesystem::path& model_path, std::stop_token stop = {});
}  // namespace mmltk::backend::models::rfdetr
