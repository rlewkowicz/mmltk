#pragma once
#include "deployment_input.h"
#include "src/backend/models/rfdetr/contract/class_layout.h"
#include "src/backend/models/rfdetr/contract/output_roles.h"
#include "src/backend/models/rfdetr/core/model_info.h"
#include "src/common/io/file_digest.h"
#include <onnx/onnx_pb.h>
#include <filesystem>
#include <map>
#include <optional>
#include <span>
#include <vector>

namespace mmltk::backend::models::rfdetr::precision {
mmltk_onnx::ModelProto read_model(const std::filesystem::path& path);
void simplify_graph(mmltk_onnx::ModelProto&);
void set_native_metadata(mmltk_onnx::ModelProto&,const ModelClassLayout&,const RfdetrOutputContract&);
void clear_deployment_fact(mmltk_onnx::ModelProto&);
void set_deployment_fact(mmltk_onnx::ModelProto&, const DeploymentArtifactFact&);
TensorInfo tensor_info(const mmltk_onnx::ValueInfoProto& value);
ModelInfo inspect(const mmltk_onnx::ModelProto& model, const std::filesystem::path& path, std::span<const RfdetrNamedOutputRole> roles = {}, std::optional<RfdetrOutputContract> contract = {}, std::optional<DeploymentArtifactFact> external = {});
class AdmittedGraph final {
public:
 using SourceFiles = std::map<std::filesystem::path, common::io::FileSnapshot>;
 AdmittedGraph(AdmittedGraph&&) = default;
 AdmittedGraph& operator=(AdmittedGraph&&) = default;
 [[nodiscard]] const mmltk_onnx::ModelProto& source() const noexcept { return source_; }
 [[nodiscard]] const AdmittedDeploymentInput& input() const noexcept { return input_; }
 [[nodiscard]] const SourceFiles& source_files() const noexcept { return source_files_; }
 [[nodiscard]] const ModelInfo& model_info() const noexcept { return model_info_; }
 void require_sources_unchanged() const;

private:
 friend AdmittedGraph open_graph(const std::filesystem::path&, const DeploymentBuild&, std::span<const RfdetrNamedOutputRole>,
                                 std::optional<RfdetrOutputContract>, const std::filesystem::path&, bool,std::optional<DeploymentArtifactFact>);
 friend AdmittedGraph open_source_graph(const std::filesystem::path&,std::span<const RfdetrNamedOutputRole>,std::optional<RfdetrOutputContract>,std::optional<DeploymentArtifactFact>,const DeploymentBuild*,bool,const std::filesystem::path&,bool);
 friend void verify_prepared_graph(const AdmittedGraph&,const mmltk_onnx::ModelProto&);
 AdmittedGraph() = default;
 std::vector<RfdetrNamedOutputRole> descriptor_roles_;
 std::optional<RfdetrOutputContract> descriptor_contract_;
 mmltk_onnx::ModelProto source_;
 AdmittedDeploymentInput input_{};
 ModelInfo model_info_;
 SourceFiles source_files_;
};
void verify_prepared_graph(const AdmittedGraph& source, const mmltk_onnx::ModelProto& model);
void stage_prepared_graph(const AdmittedGraph& source, const mmltk_onnx::ModelProto& model, const std::filesystem::path& fresh_path);
AdmittedGraph open_source_graph(const std::filesystem::path&,std::span<const RfdetrNamedOutputRole>,std::optional<RfdetrOutputContract>,std::optional<DeploymentArtifactFact>,const DeploymentBuild* = nullptr,bool as_supplied = false,const std::filesystem::path& split = {},bool materialize = true);
AdmittedGraph open_graph(const std::filesystem::path& path, const DeploymentBuild& request, std::span<const RfdetrNamedOutputRole> roles = {},
                         std::optional<RfdetrOutputContract> contract = {}, const std::filesystem::path& selected_training_split = {}, bool as_supplied = false,std::optional<DeploymentArtifactFact> external = {});
} // namespace mmltk::backend::models::rfdetr::precision
