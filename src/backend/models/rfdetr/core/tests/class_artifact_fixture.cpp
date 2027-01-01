#include "class_artifact_fixture.h"
#include <onnx/onnx_pb.h>
#include <algorithm>
#include <array>
#include <span>
#include <vector>

namespace mmltk::backend::models::rfdetr::test_support {
namespace rfdetr = mmltk::backend::models::rfdetr;

PredictRequest prediction_image_fixture(const std::filesystem::path& directory,
                                        std::int64_t batch_size,
                                        const std::filesystem::path& external_logits) {
  PredictRequest request;
  request.onnx_path = directory / "rf-detr-nano.onnx";
  write_prediction_model(request.onnx_path, 2, true, {}, batch_size, external_logits);
  const auto image = directory / "sample.ppm";
  {
    std::ofstream file(image, std::ios::binary);
    file << "P6\n2 2\n255\n" << std::string(12, char{64});
  }
  request.source_kind = PredictSourceKind::ImageFiles;
  request.image_inputs.push_back({image, "sample", 1});
  request.resolution = 8;
  request.precision = ComputePrecision::Float32;
  request.max_dets_per_image = 2;
  return request;
}

void write_prediction_model(const std::filesystem::path& path, std::int64_t queries,
                            bool include_masks, std::optional<ModelClassLayout> layout,
                            std::int64_t batch_size, const std::filesystem::path& external_logits) {
  namespace onnx = mmltk_onnx;
  onnx::ModelProto model;
  model.set_ir_version(8);
  model.add_opset_import()->set_version(13);
  if (layout) {
    auto* metadata = model.add_metadata_props();
    metadata->set_key("mmltk.rfdetr.class_layout");
    metadata->set_value(rfdetr::encode_class_layout(*layout));
  }
  auto* graph = model.mutable_graph();
  graph->set_name("prediction-delivery");
  const auto value = [](onnx::ValueInfoProto* destination, const std::string& name,
                        std::span<const std::int64_t> dimensions) {
    destination->set_name(name);
    auto* type = destination->mutable_type()->mutable_tensor_type();
    type->set_elem_type(onnx::TensorProto::FLOAT);
    for (auto extent : dimensions)
      type->mutable_shape()->add_dim()->set_dim_value(extent);
  };
  value(graph->add_input(), "images", std::array<std::int64_t, 4>{batch_size, 3, 8, 8});
  auto* mean = graph->add_node();
  mean->set_op_type("ReduceMean");
  mean->add_input("images");
  mean->add_output("mean");
  auto* keepdims = mean->add_attribute();
  keepdims->set_name("keepdims");
  keepdims->set_type(onnx::AttributeProto::INT);
  keepdims->set_i(0);
  auto* zero = graph->add_initializer();
  zero->set_name("zero");
  zero->set_data_type(onnx::TensorProto::FLOAT);
  zero->add_float_data(0.0F);
  auto* multiply = graph->add_node();
  multiply->set_op_type("Mul");
  multiply->add_input("mean");
  multiply->add_input("zero");
  multiply->add_output("offset");
  const auto output = [&](const std::string& name, std::span<const std::int64_t> dimensions,
                          std::span<const float> values) {
    value(graph->add_output(), name, dimensions);
    auto* constants = graph->add_initializer();
    constants->set_name(name + "_values");
    constants->set_data_type(onnx::TensorProto::FLOAT);
    for (auto extent : dimensions)
      constants->add_dims(extent);
    if (name == "pred_logits" && !external_logits.empty()) {
      constants->set_data_location(onnx::TensorProto::EXTERNAL);
      auto* location = constants->add_external_data();
      location->set_key("location");
      location->set_value(external_logits.lexically_relative(path.parent_path()).string());
      std::ofstream file(external_logits, std::ios::binary);
      file.exceptions(std::ios::failbit | std::ios::badbit);
      for (std::int64_t image = 0; image < batch_size; ++image)
        file.write(reinterpret_cast<const char*>(values.data()), values.size_bytes());
    } else {
      for (std::int64_t image = 0; image < batch_size; ++image)
        for (auto scalar : values)
          constants->add_float_data(scalar);
    }
    auto* add = graph->add_node();
    add->set_op_type("Add");
    add->add_input(constants->name());
    add->add_input("offset");
    add->add_output(name);
  };
  std::vector<float> logits(queries * 2, -10.F), boxes(queries * 4, .5F), masks(queries * 4, -1.F);
  logits[0] = 10.F;
  logits[3] = 9.F;
  boxes[2] = boxes[3] = 1.F;
  std::fill_n(masks.begin(), 4, 1.F);
  output("pred_logits", std::array<std::int64_t, 3>{batch_size, queries, 2}, logits);
  output("pred_boxes", std::array<std::int64_t, 3>{batch_size, queries, 4}, boxes);
  if (include_masks)
    output("pred_masks", std::array<std::int64_t, 4>{batch_size, queries, 2, 2}, masks);
  std::ofstream file(path, std::ios::binary);
  REQUIRE(model.SerializeToOstream(&file));
}
}  // namespace mmltk::backend::models::rfdetr::test_support
