module;
#ifndef ONNX_NAMESPACE
#define ONNX_NAMESPACE mmltk_onnx
#endif
#include <onnx/onnx_pb.h>
#include <filesystem>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include "precision_graph.h"
#include "precision_graph_io.h"
#include "src/backend/models/rfdetr/core/model_info.h"
#include "src/backend/models/rfdetr/core/class_layout.h"
#include "src/backend/models/rfdetr/core/artifact_publication.h"
module mmltk.backend.models.rfdetr.model_export;
namespace mmltk::backend::models::rfdetr {
namespace {
[[nodiscard]] std::runtime_error onnx_model_io_error(const char* message, const std::filesystem::path& path) { return std::runtime_error(std::string(message) + ": " + path.string()); }
void write_onnx_model(const ONNX_NAMESPACE::ModelProto& model, const std::filesystem::path& output_path) {
 if (!output_path.parent_path().empty()) { std::filesystem::create_directories(output_path.parent_path()); }
 std::ofstream output(output_path, std::ios::binary | std::ios::trunc);
 if (!output.is_open()) { throw onnx_model_io_error("failed to open ONNX model for writing", output_path); }
 if (!model.SerializeToOstream(&output)) { throw onnx_model_io_error("failed to write ONNX model", output_path); }
 output.close();
 if (!output) throw onnx_model_io_error("failed to finish ONNX model", output_path);
}
}  // namespace
void write_onnx_model_bytes(const std::string_view serialized_model, const std::filesystem::path& output_path, const ModelClassLayout& layout, const RfdetrOutputContract& contract) {
 ONNX_NAMESPACE::ModelProto model;
 if (serialized_model.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()) || !model.ParseFromArray(serialized_model.data(), static_cast<int>(serialized_model.size())))
  throw std::invalid_argument("invalid serialized ONNX model");
 precision::mark_native_trace(model, contract.task);
 precision::set_native_metadata(model, layout, contract);
 write_onnx_model(model, output_path);
}
ModelInfo load_onnx_model_info(const std::filesystem::path& model_path, std::span<const RfdetrNamedOutputRole> roles, std::optional<RfdetrOutputContract> contract) {
 return precision::inspect(precision::read_model(model_path), model_path, roles, std::move(contract));
}
void simplify_onnx_model_file(const std::filesystem::path& model_path, std::stop_token stop) {
 ClassArtifactPublication publication(model_path, {}, {}, stop);
 auto source_lease = publication.LockPreviousArtifact();
 const auto& descriptor = publication.previous_descriptor();
 const auto roles = descriptor ? descriptor->output_roles : std::vector<RfdetrNamedOutputRole>{};
 auto model = precision::read_model(publication.previous_artifact_path());
 const auto admitted = precision::inspect(model, model_path, roles, descriptor ? descriptor->output_contract : std::nullopt, descriptor ? descriptor->deployment : std::nullopt);
 const auto expected =
  admit_artifact_class_layout(admitted.num_classes, admitted.class_layout, descriptor ? std::span<const ModelClassDescriptor>(&*descriptor, 1) : std::span<const ModelClassDescriptor>{});
 source_lease = mmltk::common::io::ScopedFd{};
 precision::simplify_graph(model);
 write_onnx_model(model, publication.staged_artifact());
 const auto reopened = precision::inspect(precision::read_model(publication.staged_artifact()), publication.staged_artifact(), roles, descriptor ? descriptor->output_contract : std::nullopt,
  descriptor ? descriptor->deployment : std::nullopt);
 if (admit_artifact_class_layout(reopened.num_classes, reopened.class_layout, descriptor ? std::span<const ModelClassDescriptor>(&*descriptor, 1) : std::span<const ModelClassDescriptor>{}) !=
      expected ||
     rfdetr_output_roles(reopened) != rfdetr_output_roles(admitted) || reopened.deployment != admitted.deployment || reopened.output_contract != admitted.output_contract)
  throw std::runtime_error("ONNX simplification changed admitted class metadata");
 publication.Publish(descriptor);
}
}  // namespace mmltk::backend::models::rfdetr
