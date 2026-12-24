#include "model_info.h"
#include "keypoint_layout.h"
#include <algorithm>
#include "src/backend/ml/runtime/backend_factory.h"
namespace mmltk::backend::models::rfdetr {
namespace runtime = ml::runtime;
namespace {
[[nodiscard]] std::string runtime_element_type_name(const runtime::RuntimeElementType type) {
 switch (type) {
  case runtime::RuntimeElementType::Float16: return "float16";
  case runtime::RuntimeElementType::Float32: return "float32";
  case runtime::RuntimeElementType::Int32: return "int32";
  case runtime::RuntimeElementType::Int64: return "int64";
  case runtime::RuntimeElementType::Bool: return "bool";
 }
 throw std::invalid_argument("unsupported RF-DETR runtime element type");
}
[[nodiscard]] TensorInfo project_runtime_tensor(const runtime::RuntimeTensorDescriptor& descriptor) {
 if (descriptor.shape.rank > descriptor.shape.extents.size()) { throw std::invalid_argument("RF-DETR runtime tensor rank is invalid"); }
 TensorInfo projected;
 projected.name = descriptor.name;
 projected.dtype = runtime_element_type_name(descriptor.element_type);
 projected.shape.assign(descriptor.shape.extents.begin(), descriptor.shape.extents.begin() + descriptor.shape.rank);
 return projected;
}
}  // namespace
ModelInfo project_runtime_model(const runtime::RuntimeModelInfo& runtime_info, const std::string_view backend_name) {
 if (runtime_info.output_count > runtime_info.outputs.size()) { throw std::invalid_argument("RF-DETR runtime output count exceeds fixed metadata capacity"); }
 ModelInfo info;
 info.backend = backend_name;
 info.model_path = runtime_info.model_path.string();
 info.input = project_runtime_tensor(runtime_info.input);
 info.outputs.reserve(runtime_info.output_count);
 for (std::size_t index = 0U; index < runtime_info.output_count; ++index) { info.outputs.push_back(project_runtime_tensor(runtime_info.outputs[index])); }
 return info;
}
void require_matching_model_bindings(const ModelInfo& expected, const ModelInfo& actual) {
 const auto agrees = [](const TensorInfo& before, const TensorInfo& after) {
  return before.name == after.name && before.dtype == after.dtype && before.role == after.role &&
         std::ranges::equal(before.shape, after.shape, [](auto source, auto result) { return source < 0 || source == result; });
 };
 if (expected.input.shape != actual.input.shape || !agrees(expected.input, actual.input) || !std::ranges::equal(expected.outputs, actual.outputs, agrees) ||
     expected.output_contract != actual.output_contract || expected.class_layout != actual.class_layout)
  throw std::invalid_argument("RF-DETR model bindings or class meaning disagree with the admitted source");
}
void validate_rfdetr_output_contract(const RfdetrOutputContract& contract, const ResolvedClassLayout* layout) {
 if (contract.version != 1U || !model_task_name(contract.task)) throw std::invalid_argument("invalid RF-DETR output contract version/task");
 const KeypointTensorLayout joints(contract.keypoints_per_class);
 if (contract.task == ModelTask::Keypoints) {
  if (!joints.compact_count()) throw std::invalid_argument("keypoint artifact has no active joint schema");
  if (layout) {
   if (!layout->semantic()) throw std::invalid_argument("keypoint artifact requires named class and joint schema metadata");
   joints.require_class_layout(*layout);
  }
 } else if (!contract.keypoints_per_class.empty())
  throw std::invalid_argument("non-keypoint artifact declares joint slots");
}
RfdetrOutputRoles validate_rfdetr_output_layout(ModelInfo& info) {
 // Upstream labels and dets acquire their meaning as a model inventory. A
 // foreign producer with one coincidentally named field keeps its descriptor.
 const bool upstream = std::ranges::all_of(info.outputs, [](const TensorInfo& tensor) { return RfdetrOutputSchema::canonical_role(tensor.name, true) != RfdetrOutputRole::Unspecified; }) &&
                       std::ranges::any_of(info.outputs, [](const TensorInfo& tensor) { return RfdetrOutputSchema::canonical_role(tensor.name, true) == RfdetrOutputRole::Boxes; }) &&
                       std::ranges::any_of(info.outputs, [](const TensorInfo& tensor) { return RfdetrOutputSchema::canonical_role(tensor.name, true) == RfdetrOutputRole::Logits; });
 RfdetrOutputRoles roles;
 for (std::size_t index = 0; index < info.outputs.size(); ++index) {
  auto& output = info.outputs[index];
  auto role = output.role;
  const auto canonical = RfdetrOutputSchema::canonical_role(output.name, upstream);
  if (role == RfdetrOutputRole::Unspecified)
   role = canonical;
  else if (canonical != RfdetrOutputRole::Unspecified && canonical != role)
   throw std::invalid_argument("RF-DETR output role contradicts canonical tensor name");
  std::size_t rank = 0;
  RfdetrOutputSchema::visit([&]<RfdetrOutputRole Role>(RfdetrOutputPolicy facts) {
   if (role == Role) {
    if (roles.index<Role>()) throw std::invalid_argument("ambiguous RF-DETR output roles");
    roles.resolve<Role>(index);
    rank = facts.rank;
   }
  });
  if (rank == 0) throw std::invalid_argument("ambiguous RF-DETR output roles");
  output.role = role;
  if (output.shape.size() != rank || output.shape[0] == 0 || output.shape[0] < -1 || output.shape[1] <= 0 || output.shape[2] <= 0 || (role == RfdetrOutputRole::Boxes && output.shape[2] != 4) ||
      std::any_of(output.shape.begin() + 3, output.shape.end(), [](auto extent) { return extent <= 0; }))
   throw std::invalid_argument("invalid RF-DETR output shape");
 }
 RfdetrOutputSchema::visit([&]<RfdetrOutputRole Role>(RfdetrOutputPolicy facts) {
  if (!facts.task && !roles.index<Role>()) throw std::invalid_argument("RF-DETR requires declared logits and boxes outputs");
 });
 const auto logits = roles.index<RfdetrOutputRole::Logits>();
 const auto keypoints = roles.index<RfdetrOutputRole::Keypoints>();
 const auto& shape = info.outputs[*logits].shape;
 for (const auto& output : info.outputs)
  if (output.shape[1] != shape[1] || (output.shape[0] > 0 && shape[0] > 0 && output.shape[0] != shape[0])) throw std::invalid_argument("RF-DETR output batch/query axes disagree");
 std::optional<ModelTask> inferred_task;
 RfdetrOutputSchema::visit([&]<RfdetrOutputRole Role>(RfdetrOutputPolicy facts) {
  if (facts.task && roles.index<Role>()) {
   if (inferred_task && inferred_task != facts.task) throw std::invalid_argument("RF-DETR masks and keypoints are mutually exclusive");
   inferred_task = facts.task;
  }
 });
 if (!info.output_contract) {
  if (keypoints) throw std::invalid_argument("keypoint artifacts require explicit task and joint schema metadata");
  info.output_contract = RfdetrOutputContract{1U, inferred_task.value_or(ModelTask::Detection), {}};
 }
 const auto& contract = *info.output_contract;
 validate_rfdetr_output_contract(contract);
 RfdetrOutputSchema::visit([&]<RfdetrOutputRole Role>(RfdetrOutputPolicy facts) {
  if (facts.supports(contract.task) != roles.index<Role>().has_value()) throw std::invalid_argument("RF-DETR output roles disagree with task metadata");
 });
 if (keypoints) {
  const KeypointTensorLayout joints(contract.keypoints_per_class);
  const auto& joint_shape = info.outputs[*keypoints].shape;
  if (joints.compact_count() == 0 || joints.slot_count() > shape[2] || joint_shape[2] != joints.padded_count() || joint_shape[3] != KeypointPredictionPacket::size)
   throw std::invalid_argument("RF-DETR keypoint output shape disagrees with explicit schema");
  if (info.class_layout) {
   const ResolvedClassLayout resolved(*info.class_layout);
   validate_rfdetr_output_contract(contract, &resolved);
  }
 } else if (!contract.keypoints_per_class.empty())
  throw std::invalid_argument("non-keypoint artifact declares joint slots");
 for (const auto& output : info.outputs)
  if (output.dtype != info.outputs[*logits].dtype || (output.dtype != "float32" && output.dtype != "float16" && output.dtype != "bfloat16" && output.dtype != "float64"))
   throw std::invalid_argument("RF-DETR output dtypes disagree or are not floating point");
 info.num_queries = shape[1];
 info.num_classes = shape[2];
 info.has_masks = roles.index<RfdetrOutputRole::Masks>().has_value();
 return roles;
}
}  // namespace mmltk::backend::models::rfdetr
