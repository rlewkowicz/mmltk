#include "model_info.h"
#include "keypoint_layout.h"
#include "pch_std.h"
#include "backend/ml/runtime/backend_factory.h"

namespace mmltk::backend::models::rfdetr {
/// Supplies backend-neutral tensor descriptions for RF-DETR binding projection.
namespace runtime = ml::runtime;

namespace {
/// Copies the active axes and canonical element name and rejects unsupported runtime element types.
[[nodiscard]] TensorInfo project_runtime_tensor(
    const runtime::RuntimeTensorDescriptor& descriptor) {
  const auto axes = descriptor.shape.active("RF-DETR runtime tensor rank is invalid");
  TensorInfo projected;
  projected.name = descriptor.name;
  projected.dtype = runtime::runtime_element(descriptor.element_type).name;
  if (projected.dtype.empty())
    throw std::invalid_argument("unsupported RF-DETR runtime element type");
  projected.shape.assign(axes.begin(), axes.end());
  return projected;
}
}  // namespace

ModelInfo project_runtime_model(const runtime::RuntimeModelInfo& runtime_info,
                                const std::string_view backend_name) {
  if (runtime_info.output_count > runtime_info.outputs.size()) {
    throw std::invalid_argument("RF-DETR runtime output count exceeds fixed metadata capacity");
  }
  ModelInfo info;
  info.backend = backend_name;
  info.model_path = runtime_info.model_path.string();
  info.input = project_runtime_tensor(runtime_info.input);
  info.outputs.reserve(runtime_info.output_count);
  for (std::size_t index = 0U; index < runtime_info.output_count; ++index) {
    info.outputs.push_back(project_runtime_tensor(runtime_info.outputs[index]));
  }
  return info;
}

void ModelInfo::resolve_outputs(std::span<const RfdetrNamedOutputRole> roles,
                                const std::optional<RfdetrOutputContract>& contract) {
  admit_artifact_fact(output_contract, contract,
                      "ONNX task/schema metadata disagrees with descriptor");
  apply_rfdetr_output_roles(*this, roles);
  static_cast<void>(validate_rfdetr_output_layout(*this));
}

void ModelInfo::admit_layout(ModelClassLayout layout) {
  if (layout.slots.size() != static_cast<std::size_t>(num_classes))
    throw std::invalid_argument("class layout disagrees with artifact output width");
  if (output_contract && output_contract->task == ModelTask::Keypoints) {
    const ResolvedClassLayout resolved(layout);
    validate_rfdetr_output_contract(*output_contract, &resolved);
  }
  class_layout = std::move(layout);
}

ModelClassDescriptor ModelInfo::descriptor() const {
  ModelClassDescriptor result{.artifact_sha256 = {},
                              .layout = class_layout.value(),
                              .output_roles = rfdetr_output_roles(*this),
                              .output_contract = output_contract,
                              .deployment = deployment};
  result.version = result.required_version();
  return result;
}

ModelInfo bind_runtime_model(const runtime::RuntimeModelInfo& model, std::string_view backend,
                             std::span<const RfdetrNamedOutputRole> roles,
                             const std::optional<RfdetrOutputContract>& contract,
                             std::optional<ModelClassLayout> layout,
                             std::optional<DeploymentArtifactFact> deployment) {
  auto info = project_runtime_model(model, backend);
  info.class_layout = std::move(layout);
  info.deployment = std::move(deployment);
  info.resolve_outputs(roles, contract);
  return info;
}

ModelInfo bind_runtime_model(const runtime::RuntimeModelInfo& model, std::string_view backend,
                             const ModelInfo& source) {
  auto actual = bind_runtime_model(model, backend, rfdetr_output_roles(source),
                                   source.output_contract, source.class_layout, source.deployment);
  require_matching_model_bindings(source, actual);
  return actual;
}

void require_matching_model_bindings(const ModelInfo& expected, const ModelInfo& actual) {
  const auto agrees = [](const TensorInfo& before, const TensorInfo& after) {
    return before.name == after.name && before.dtype == after.dtype && before.role == after.role &&
           std::ranges::equal(before.shape, after.shape, [](auto source, auto result) {
             return source < 0 || source == result;
           });
  };
  if (expected.input.shape != actual.input.shape || !agrees(expected.input, actual.input) ||
      !std::ranges::equal(expected.outputs, actual.outputs, agrees) ||
      expected.output_contract != actual.output_contract ||
      expected.class_layout != actual.class_layout)
    throw std::invalid_argument(
        "RF-DETR model bindings or class meaning disagree with the admitted source");
}

namespace {
/// Checks task and version evidence and requires active joint counts exclusively for pose
/// artifacts.
KeypointTensorLayout admitted_joints(const RfdetrOutputContract& contract) {
  if (contract.version != 1U || !model_task_name(contract.task))
    throw std::invalid_argument("invalid RF-DETR output contract version/task");
  KeypointTensorLayout joints(contract.keypoints_per_class);
  if (contract.task == ModelTask::Keypoints) {
    if (!joints.compact_count())
      throw std::invalid_argument("keypoint artifact has no active joint schema");
  } else if (!contract.keypoints_per_class.empty())
    throw std::invalid_argument("non-keypoint artifact declares joint slots");
  return joints;
}

/// Requires named class semantics and checks the physical joint layout against that catalog.
void require_joint_layout(const KeypointTensorLayout& joints, const ResolvedClassLayout& layout) {
  if (!layout.semantic())
    throw std::invalid_argument("keypoint artifact requires named class and joint schema metadata");
  joints.require_class_layout(layout);
}
}  // namespace

void validate_rfdetr_output_contract(const RfdetrOutputContract& contract,
                                     const ResolvedClassLayout* layout) {
  const auto joints = admitted_joints(contract);
  if (layout && contract.task == ModelTask::Keypoints)
    require_joint_layout(joints, *layout);
}

RfdetrOutputRoles validate_rfdetr_output_layout(ModelInfo& info) {
  // Upstream labels and dets acquire their meaning as a model inventory. A
  // foreign producer with one coincidentally named field keeps its descriptor.
  const bool upstream =
      std::ranges::all_of(info.outputs,
                          [](const TensorInfo& tensor) {
                            return RfdetrOutputSchema::canonical_role(tensor.name, true) !=
                                   RfdetrOutputRole::Unspecified;
                          }) &&
      std::ranges::any_of(info.outputs,
                          [](const TensorInfo& tensor) {
                            return RfdetrOutputSchema::canonical_role(tensor.name, true) ==
                                   RfdetrOutputRole::Boxes;
                          }) &&
      std::ranges::any_of(info.outputs, [](const TensorInfo& tensor) {
        return RfdetrOutputSchema::canonical_role(tensor.name, true) == RfdetrOutputRole::Logits;
      });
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
        if (roles.index<Role>())
          throw std::invalid_argument("ambiguous RF-DETR output roles");
        roles.resolve<Role>(index);
        rank = facts.rank;
      }
    });
    if (rank == 0)
      throw std::invalid_argument("ambiguous RF-DETR output roles");
    output.role = role;
    if (output.shape.size() != rank || output.shape[0] == 0 || output.shape[0] < -1 ||
        output.shape[1] <= 0 || output.shape[2] <= 0 ||
        (role == RfdetrOutputRole::Boxes && output.shape[2] != 4) ||
        std::any_of(
            output.shape.begin() + 3, output.shape.end(), [](auto extent) { return extent <= 0; }))
      throw std::invalid_argument("invalid RF-DETR output shape");
  }
  RfdetrOutputSchema::visit([&]<RfdetrOutputRole Role>(RfdetrOutputPolicy facts) {
    if (!facts.task && !roles.index<Role>())
      throw std::invalid_argument("RF-DETR requires declared logits and boxes outputs");
  });
  const auto logits = roles.index<RfdetrOutputRole::Logits>();
  const auto keypoints = roles.index<RfdetrOutputRole::Keypoints>();
  const auto& shape = info.outputs[*logits].shape;
  for (const auto& output : info.outputs)
    if (output.shape[1] != shape[1] ||
        (output.shape[0] > 0 && shape[0] > 0 && output.shape[0] != shape[0]))
      throw std::invalid_argument("RF-DETR output batch/query axes disagree");
  std::optional<ModelTask> inferred_task;
  RfdetrOutputSchema::visit([&]<RfdetrOutputRole Role>(RfdetrOutputPolicy facts) {
    if (facts.task && roles.index<Role>()) {
      if (inferred_task && inferred_task != facts.task)
        throw std::invalid_argument("RF-DETR masks and keypoints are mutually exclusive");
      inferred_task = facts.task;
    }
  });
  if (!info.output_contract) {
    if (keypoints)
      throw std::invalid_argument(
          "keypoint artifacts require explicit task and joint schema metadata");
    info.output_contract =
        RfdetrOutputContract{1U, inferred_task.value_or(ModelTask::Detection), {}};
  }
  const auto& contract = *info.output_contract;
  const auto joints = admitted_joints(contract);
  RfdetrOutputSchema::visit([&]<RfdetrOutputRole Role>(RfdetrOutputPolicy facts) {
    if (facts.supports(contract.task) != roles.index<Role>().has_value())
      throw std::invalid_argument("RF-DETR output roles disagree with task metadata");
  });
  if (keypoints) {
    const auto& joint_shape = info.outputs[*keypoints].shape;
    if (joints.slot_count() > shape[2] || joint_shape[2] != joints.padded_count() ||
        joint_shape[3] != KeypointPredictionPacket::size)
      throw std::invalid_argument("RF-DETR keypoint output shape disagrees with explicit schema");
    if (info.class_layout)
      require_joint_layout(joints, ResolvedClassLayout(*info.class_layout));
  }
  for (const auto& output : info.outputs)
    if (output.dtype != info.outputs[*logits].dtype ||
        (output.dtype != "float32" && output.dtype != "float16" && output.dtype != "bfloat16" &&
         output.dtype != "float64"))
      throw std::invalid_argument("RF-DETR output dtypes disagree or are not floating point");
  if (info.class_layout && info.class_layout->slots.size() != static_cast<std::size_t>(shape[2]))
    throw std::invalid_argument("ONNX class layout disagrees with logits width");
  info.resolved_roles = roles;
  info.num_queries = shape[1];
  info.num_classes = shape[2];
  info.has_masks = roles.index<RfdetrOutputRole::Masks>().has_value();
  return roles;
}
}  // namespace mmltk::backend::models::rfdetr
