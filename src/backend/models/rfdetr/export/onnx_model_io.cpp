module;
#ifndef ONNX_NAMESPACE
#define ONNX_NAMESPACE mmltk_onnx
#endif
#include <onnx/checker.h>
#include <onnx/onnx_pb.h>
#include <onnx/shape_inference/implementation.h>
#include <filesystem>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include "onnx_graph.h"
#include "precision_graph.h"
#include "precision_graph_io.h"
#include "src/backend/models/rfdetr/core/model_info.h"
#include "src/backend/models/rfdetr/core/class_layout.h"
#include "src/backend/models/rfdetr/core/artifact_publication.h"
#include "src/frameworks/reflection/reflection_metadata.h"
module mmltk.backend.models.rfdetr.model_export;
import mmltk.common.logging.mmltk_logging;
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
void run_onnx_simplify(ONNX_NAMESPACE::ModelProto& model) {
 try {
  mmltk::common::logging::info([](auto& logger) { logger.info("onnx: checking exported model..."); });
  ONNX_NAMESPACE::checker::check_model(model);
  mmltk::common::logging::info([](auto& logger) { logger.info("onnx: running shape inference..."); });
  precision::infer_shapes(model);
  mmltk::common::logging::info([](auto& logger) { logger.info("onnx: shape inference complete"); });
 } catch (const ONNX_NAMESPACE::checker::ValidationError& error) {
  throw std::runtime_error(std::string("RF-DETR ONNX simplify failed: ONNX checker "
                                       "rejected the model: ") +
                           error.what());
 } catch (const ONNX_NAMESPACE::InferenceError& error) {
  throw std::runtime_error(std::string("RF-DETR ONNX simplify failed: ONNX shape inference "
                                       "rejected the model: ") +
                           error.what());
 } catch (const std::exception& error) { throw std::runtime_error(std::string("RF-DETR ONNX simplify failed: ") + error.what()); }
}
}  // namespace
void write_onnx_model_bytes(const std::string_view serialized_model, const std::filesystem::path& output_path, const ModelClassLayout& layout, const RfdetrOutputContract& contract) {
 ONNX_NAMESPACE::ModelProto model;
 if (serialized_model.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()) || !model.ParseFromArray(serialized_model.data(), static_cast<int>(serialized_model.size())))
  throw std::invalid_argument("invalid serialized ONNX model");
 precision::mark_native_trace(model, contract.task);
 auto* metadata = model.add_metadata_props();
 metadata->set_key("mmltk.rfdetr.class_layout");
 metadata->set_value(encode_class_layout(layout));
 metadata = model.add_metadata_props();
 metadata->set_key("mmltk.rfdetr.output_contract");
 metadata->set_value(encode_output_contract(contract));
 ModelInfo info;
 info.class_layout = layout;
 info.output_contract = contract;
 for (const auto& output : model.graph().output()) info.outputs.push_back(precision::tensor_info(output));
 static_cast<void>(validate_rfdetr_output_layout(info));
 for (int index = 0; index < model.graph().output_size(); ++index) {
  auto* role = model.mutable_graph()->mutable_output(index)->add_metadata_props();
  role->set_key("mmltk.rfdetr.output_role");
  role->set_value(std::string(mmltk::frameworks::reflection::enum_name(info.outputs[index].role)));
 }
 write_onnx_model(model, output_path);
}
ModelInfo load_onnx_model_info(const std::filesystem::path& model_path, std::span<const RfdetrNamedOutputRole> roles, std::optional<RfdetrOutputContract> contract) {
 return precision::inspect(precision::read_model(model_path), model_path, roles, std::move(contract));
}
void simplify_onnx_model_file(const std::filesystem::path& model_path) {
 ClassArtifactPublication publication(model_path);
 auto source_lease = publication.LockPreviousArtifact();
 const auto& descriptor = publication.previous_descriptor();
 const auto roles = descriptor ? descriptor->output_roles : std::vector<RfdetrNamedOutputRole>{};
 const auto admitted = load_onnx_model_info(model_path, roles, descriptor ? descriptor->output_contract : std::nullopt);
 const auto expected =
  admit_artifact_class_layout(admitted.num_classes, admitted.class_layout, descriptor ? std::span<const ModelClassDescriptor>(&*descriptor, 1) : std::span<const ModelClassDescriptor>{});
 auto model = precision::read_model(model_path);
 source_lease = mmltk::common::io::ScopedFd{};
 run_onnx_simplify(model);
 write_onnx_model(model, publication.staged_artifact());
 const auto reopened = load_onnx_model_info(publication.staged_artifact(), roles, descriptor ? descriptor->output_contract : std::nullopt);
 if (admit_artifact_class_layout(reopened.num_classes, reopened.class_layout, descriptor ? std::span<const ModelClassDescriptor>(&*descriptor, 1) : std::span<const ModelClassDescriptor>{}) !=
      expected ||
     rfdetr_output_roles(reopened) != rfdetr_output_roles(admitted) || reopened.output_contract != admitted.output_contract)
  throw std::runtime_error("ONNX simplification changed admitted class metadata");
 publication.Publish(descriptor);
}
}  // namespace mmltk::backend::models::rfdetr
