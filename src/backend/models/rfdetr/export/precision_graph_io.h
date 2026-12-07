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
struct AdmittedGraph final {
 mmltk_onnx::ModelProto source;
 AdmittedDeploymentInput input;
 // Verify these snapshots when hashing or publishing the complete source bundle.
 std::map<std::filesystem::path, common::io::FileSnapshot> source_files;
};
AdmittedGraph open_graph(const std::filesystem::path& path, const DeploymentBuild& request, std::span<const RfdetrNamedOutputRole> roles = {},
                         std::optional<RfdetrOutputContract> contract = {}, const std::filesystem::path& selected_training_split = {});
} // namespace mmltk::backend::models::rfdetr::precision
