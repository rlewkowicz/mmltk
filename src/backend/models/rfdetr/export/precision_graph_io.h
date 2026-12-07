#pragma once
#include "precision_graph.h"
#include "src/common/io/file_digest.h"
#include <map>
#include "src/backend/models/rfdetr/core/model_info.h"
namespace mmltk::backend::models::rfdetr::precision {
Model read_model(const std::filesystem::path& path);
TensorInfo tensor_info(const Value& value);
ModelInfo inspect(const Model& model, const std::filesystem::path& path, std::span<const RfdetrNamedOutputRole> roles = {}, std::optional<RfdetrOutputContract> contract = {});
struct AdmittedGraph final {
 Model source;
 AdmittedDeploymentInput input;
 // Verify these snapshots when hashing or publishing the complete source bundle.
 std::map<std::filesystem::path, common::io::FileSnapshot> source_files;
};
AdmittedGraph open_graph(const std::filesystem::path& path, const DeploymentBuild& request, std::span<const RfdetrNamedOutputRole> roles = {},
                         std::optional<RfdetrOutputContract> contract = {}, const std::filesystem::path& selected_training_split = {});
} // namespace mmltk::backend::models::rfdetr::precision
