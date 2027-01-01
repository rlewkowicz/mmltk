#pragma once
#include <cstddef>
#include <array>
#include <algorithm>
#include <span>
#include <cstdint>
#include <limits>
#include <sstream>
#include <optional>
#include <stdexcept>
#include "backend/models/rfdetr/contract/class_layout.h"
#include "backend/models/rfdetr/contract/output_roles.h"
#include <string>
#include <string_view>
#include "backend/models/rfdetr/contract/deployment.h"
#include <vector>

namespace mmltk::backend::ml::runtime {
struct RuntimeModelInfo;
}

namespace mmltk::backend::models::rfdetr {
/// Describes a named model binding with its declared axes, scalar precision and optional RF-DETR
/// meaning.
struct TensorInfo {
  /// Identifies the binding in the producer’s tensor inventory.
  std::string name;
  /// Lists tensor extents in binding order, with negative source extents permitting output
  /// specialization.
  std::vector<int64_t> shape;
  /// Names the runtime element type used for compatibility checks.
  std::string dtype;
  /// Records the tensor’s semantic output position when known.
  RfdetrOutputRole role = RfdetrOutputRole::Unspecified;
};
struct ModelInfo;

/// Stores verified output positions by canonical executable role.
class RfdetrOutputRoles final {
public:
  /// Returns the zero-based binding index for a role or an empty result if absent.
  template <RfdetrOutputRole Role>
  [[nodiscard]] std::optional<std::size_t> index() const noexcept {
    const auto value = indices_[RfdetrOutputSchema::index<Role>()];
    return value == kAbsent ? std::nullopt : std::optional{value};
  }

private:
  friend RfdetrOutputRoles validate_rfdetr_output_layout(ModelInfo&);

  /// Associates a compile-time output role with its validated binding ordinal.
  template <RfdetrOutputRole Role>
  void resolve(std::size_t index) noexcept {
    indices_[RfdetrOutputSchema::index<Role>()] = index;
  }

  /// Uses the largest representable index to distinguish missing roles from binding zero.
  inline static constexpr auto kAbsent = std::numeric_limits<std::size_t>::max();
  /// Keeps a fixed slot per executable role, initially marked absent.
  std::array<std::size_t, kRfdetrExecutableOutputCount> indices_ = [] {
    std::array<std::size_t, kRfdetrExecutableOutputCount> result;
    result.fill(kAbsent);
    return result;
  }();
};

/// Collects runtime input and output descriptions with the admitted task and class interpretation.
struct ModelInfo {
  /// Identifies the inference implementation that supplied the tensor bindings.
  std::string backend;
  /// Preserves the path reported by the runtime for this artifact.
  std::string model_path;
  /// Describes the input geometry that must remain exact across backend bindings.
  TensorInfo input;
  /// Preserves the producer’s ordered output tensor inventory.
  std::vector<TensorInfo> outputs;
  /// Reports the query axis resolved from the logits binding.
  int64_t num_queries = 0;
  /// Limits automatic query resolution when an artifact supplies a model-specific cap.
  int64_t automatic_num_queries_cap = 0;
  /// Reports the physical logit width including any nonforeground slots.
  int64_t num_classes = 0;
  /// Indicates whether validation resolved a segmentation output.
  bool has_masks = false;
  /// Carries the optional classifier layout admitted for this artifact.
  std::optional<ModelClassLayout> class_layout;
  /// Supplies explicit task and joint schema evidence for output validation.
  std::optional<RfdetrOutputContract> output_contract;
  /// Preserves optional deployment facts when rebuilding an artifact descriptor.
  std::optional<DeploymentArtifactFact> deployment{};
  /// Maps approved semantic roles to their current output indices.
  RfdetrOutputRoles resolved_roles{};
  /// Reconciles task metadata, applies named roles and verifies the resulting output tensors.
  void resolve_outputs(std::span<const RfdetrNamedOutputRole>,
                       const std::optional<RfdetrOutputContract>&);
  /// Accepts a width-compatible class layout after checking pose schema consistency where required.
  void admit_layout(ModelClassLayout);
  /// Builds a versioned descriptor with the artifact digest unset and throws if no class layout has
  /// been admitted.
  [[nodiscard]] ModelClassDescriptor descriptor() const;
};

/// Projects active runtime bindings into model metadata and rejects an excessive output count.
[[nodiscard]] ModelInfo project_runtime_model(const ml::runtime::RuntimeModelInfo&,
                                              std::string_view);
/// Binds runtime tensors with supplied roles and optional task, class and deployment metadata
/// before validating outputs.
[[nodiscard]] ModelInfo bind_runtime_model(const ml::runtime::RuntimeModelInfo&, std::string_view,
                                           std::span<const RfdetrNamedOutputRole>,
                                           const std::optional<RfdetrOutputContract>&,
                                           std::optional<ModelClassLayout>,
                                           std::optional<DeploymentArtifactFact>);
/// Reuses the source model’s semantic metadata and checks the actual bindings against it.
[[nodiscard]] ModelInfo bind_runtime_model(const ml::runtime::RuntimeModelInfo&, std::string_view,
                                           const ModelInfo& source);
/// Requires exact input geometry and matching names, types, roles and schemas while permitting
/// unknown output axes to specialize.
void require_matching_model_bindings(const ModelInfo& expected, const ModelInfo& actual);

/// Applies declared roles by binding name and rejects excessive, absent, unspecified or
/// contradictory declarations.
inline void apply_rfdetr_output_roles(ModelInfo& info,
                                      std::span<const RfdetrNamedOutputRole> roles) {
  if (roles.size() > kMaximumNamedOutputRoles)
    throw std::invalid_argument("too many RF-DETR output roles");
  for (const auto& declared : roles) {
    auto output = std::ranges::find(info.outputs, declared.name, &TensorInfo::name);
    if (output == info.outputs.end() || declared.role == RfdetrOutputRole::Unspecified ||
        (output->role != RfdetrOutputRole::Unspecified && output->role != declared.role))
      throw std::invalid_argument("RF-DETR output role metadata disagrees with artifact");
    output->role = declared.role;
  }
}

/// Returns named role records in the model’s existing output order.
[[nodiscard]] inline std::vector<RfdetrNamedOutputRole> rfdetr_output_roles(const ModelInfo& info) {
  std::vector<RfdetrNamedOutputRole> result;
  result.reserve(info.outputs.size());
  for (const auto& output : info.outputs)
    result.push_back({output.name, output.role});
  return result;
}

/// Formats tensor extents as a bracketed comma-separated sequence.
[[nodiscard]] inline std::string format_shape(const std::vector<int64_t>& shape) {
  std::ostringstream stream;
  stream << "[";
  for (std::size_t index = 0; index < shape.size(); ++index) {
    if (index > 0) {
      stream << ", ";
    }
    stream << shape[index];
  }
  stream << "]";
  return stream.str();
}
class ResolvedClassLayout;
/// Checks supported task metadata and joint counts against any supplied resolved class layout.
void validate_rfdetr_output_contract(const RfdetrOutputContract&,
                                     const ResolvedClassLayout* layout = nullptr);
/// Validates shared prediction axes, required outputs, task-specific shapes and floating precision
/// and records resolved roles.
[[nodiscard]] RfdetrOutputRoles validate_rfdetr_output_layout(ModelInfo& info);
}  // namespace mmltk::backend::models::rfdetr
