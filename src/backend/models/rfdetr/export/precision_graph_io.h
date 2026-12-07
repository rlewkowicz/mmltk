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

namespace mmltk::backend::models::rfdetr::precision {
mmltk_onnx::ModelProto read_model(const std::filesystem::path& path);
TensorInfo tensor_info(const mmltk_onnx::ValueInfoProto& value);
ModelInfo inspect(const mmltk_onnx::ModelProto& model, const std::filesystem::path& path, std::span<const RfdetrNamedOutputRole> roles = {}, std::optional<RfdetrOutputContract> contract = {});
class AdmittedGraph final {
public:
 using SourceFiles = std::map<std::filesystem::path, common::io::FileSnapshot>;
 AdmittedGraph(AdmittedGraph&&) = default;
 AdmittedGraph& operator=(AdmittedGraph&&) = default;
 [[nodiscard]] const mmltk_onnx::ModelProto& source() const noexcept { return source_; }
 [[nodiscard]] const AdmittedDeploymentInput& input() const noexcept { return input_; }
 [[nodiscard]] const SourceFiles& source_files() const noexcept { return source_files_; }
 void require_sources_unchanged() const;

private:
 friend AdmittedGraph open_graph(const std::filesystem::path&, const DeploymentBuild&, std::span<const RfdetrNamedOutputRole>,
                                 std::optional<RfdetrOutputContract>, const std::filesystem::path&);
 AdmittedGraph() = default;
 mmltk_onnx::ModelProto source_;
 AdmittedDeploymentInput input_{};
 SourceFiles source_files_;
};
AdmittedGraph open_graph(const std::filesystem::path& path, const DeploymentBuild& request, std::span<const RfdetrNamedOutputRole> roles = {},
                         std::optional<RfdetrOutputContract> contract = {}, const std::filesystem::path& selected_training_split = {});
} // namespace mmltk::backend::models::rfdetr::precision
