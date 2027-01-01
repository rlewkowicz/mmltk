#pragma once
#include "frameworks/reflection/reflected_declarations.h"
#include "frameworks/reflection/reflection_metadata.h"
#include <cstdint>
#include <cstddef>
#include <compare>
#include <meta>
#include <optional>
#include <string>
#include <string_view>
#include "model_topology.h"
#include "mmltk/frameworks/reflection/materializer.h"

namespace mmltk::backend::models::rfdetr {
/// Describes one model output’s accepted names, tensor rank and task availability.
struct RfdetrOutputPolicy final {
  /// Canonical tensor name used by native exports.
  std::string_view name{};
  /// Alternate output spelling recognized in upstream graphs.
  std::string_view upstream_name{};
  /// Expected number of tensor dimensions, zero for reserved roles.
  std::uint8_t rank = 0;
  /// Include this role in graph binding and dispatch.
  bool executable = false;
  /// Optional restriction to one task, absent for shared outputs.
  std::optional<ModelTask> task{};

  /// Require an executable role compatible with the selected task.
  [[nodiscard]] constexpr bool supports(ModelTask selected) const noexcept {
    return executable && (!task || *task == selected);
  }
};

/// Encodes output facts as compile-time enumerator metadata.
struct RfdetrOutputDeclaration final {
  /// Static native spelling of the graph output.
  const char* name;
  /// Static upstream spelling of the same output.
  const char* upstream_name;
  /// Tensor dimensionality declared by the role.
  std::uint8_t rank;
  /// Whether this declaration participates in execution.
  bool executable;
  /// Whether a task restriction accompanies this role.
  bool has_task;
  /// Task restriction used only when explicitly declared.
  ModelTask task;

  /// Materialize static names and encode an optional task constraint.
  consteval RfdetrOutputDeclaration(std::string_view output_name = {},
                                    std::string_view external_name = {},
                                    std::uint8_t output_rank = 0, bool can_execute = false,
                                    std::optional<ModelTask> selected_task = {})
      : name(std::define_static_string(output_name)),
        upstream_name(std::define_static_string(external_name)),
        rank(output_rank),
        executable(can_execute),
        has_task(selected_task.has_value()),
        task(selected_task.value_or(ModelTask::Detection)) {}
};
/// Identifies tensors independently of their names and binding positions.
enum class RfdetrOutputRole : std::uint8_t {
  /// No recognized tensor role has been assigned.
  Unspecified[[= RfdetrOutputDeclaration{}]] = 0,
  /// Rank-three class logits indexed by batch, query and output slot.
  Logits[[= RfdetrOutputDeclaration{"pred_logits", "labels", 3, true}]] = 1,
  /// Rank-three box predictions indexed by batch, query and coordinate.
  Boxes[[= RfdetrOutputDeclaration{"pred_boxes", "dets", 3, true}]] = 2,
  /// Rank-four segmentation logits carrying spatial mask planes.
  Masks[[= RfdetrOutputDeclaration{"pred_masks", "masks", 4, true, ModelTask::Segmentation}]] = 3,
  /// Rank-four pose predictions carrying per-query joints.
  Keypoints[[= RfdetrOutputDeclaration{"pred_keypoints", "keypoints", 4, true,
                                       ModelTask::Keypoints}]] = 4,
  /// Reserved identity for separate keypoint scores without an executable binding.
  KeypointScores[[= RfdetrOutputDeclaration{}]] = 5,
  /// Reserved identity for keypoint precision outside current graph outputs.
  KeypointPrecision[[= RfdetrOutputDeclaration{}]] = 6,
};
MMLTK_REFLECT_ENUM(RfdetrOutputRole)

/// Projects graph bindings and task-specific counts from reflected role metadata.
struct RfdetrOutputSchema final {
  /// All declared roles in stable numeric order, including reserved values.
  inline static constexpr auto members =
      std::define_static_array(std::meta::enumerators_of(^^RfdetrOutputRole));

  /// Check role metadata at compile time and expose its binding policy.
  template <std::meta::info Member>
  [[nodiscard]] static consteval RfdetrOutputPolicy policy() {
    constexpr auto declaration =
        mmltk::frameworks::reflection::reflected_annotation<Member, RfdetrOutputDeclaration>();
    constexpr RfdetrOutputPolicy result{
      declaration.name, declaration.upstream_name, declaration.rank, declaration.executable,
      declaration.has_task ? std::optional{declaration.task} : std::nullopt};
    static_assert(result.executable
                      ? !result.name.empty() && !result.upstream_name.empty() && result.rank >= 3
                      : result.name.empty() && result.upstream_name.empty() && result.rank == 0 &&
                            !result.task);
    static_assert(!result.task || mmltk::frameworks::reflection::enum_contains(*result.task));
    return result;
  }

  /// Visit only executable outputs in declaration order.
  template <class Visitor>
  static constexpr void visit(Visitor&& visitor) {
    template for (constexpr auto member : members) {
      constexpr auto facts = policy<member>();
      if constexpr (facts.executable)
        visitor.template operator()<std::meta::extract<RfdetrOutputRole>(member)>(facts);
    }
  }

  /// Resolve the dense binding index at compile time, rejecting reserved roles.
  template <RfdetrOutputRole Role>
  [[nodiscard]] static consteval std::size_t index() {
    std::size_t current = 0, result = members.size();
    visit([&]<RfdetrOutputRole Candidate>(RfdetrOutputPolicy) {
      if constexpr (Role == Candidate)
        result = current;
      ++current;
    });
    if (result == members.size())
      throw "RF-DETR output role is not executable";
    return result;
  }

  /// Count executable outputs required for the selected task.
  [[nodiscard]] static constexpr std::size_t count(ModelTask task) {
    std::size_t result = 0;
    visit([&]<RfdetrOutputRole>(RfdetrOutputPolicy facts) { result += facts.supports(task); });
    return result;
  }

  /// Match a native or upstream name exactly, returning unspecified on failure.
  [[nodiscard]] static constexpr RfdetrOutputRole canonical_role(std::string_view name,
                                                                 bool upstream = false) {
    auto result = RfdetrOutputRole::Unspecified;
    visit([&]<RfdetrOutputRole Role>(RfdetrOutputPolicy facts) {
      if ((upstream ? facts.upstream_name : facts.name) == name)
        result = Role;
    });
    return result;
  }
};

/// Number of executable bindings across all supported tasks.
inline constexpr std::size_t kRfdetrExecutableOutputCount = [] consteval {
  std::size_t count = 0;
  RfdetrOutputSchema::visit([&]<RfdetrOutputRole>(RfdetrOutputPolicy) { ++count; });
  return count;
}();
static_assert([]<class Schema>() consteval {
  std::size_t identity = 0;
  template for (constexpr auto member : Schema::members) {
    if (static_cast<std::size_t>(std::meta::extract<RfdetrOutputRole>(member)) != identity++)
      return false;
    constexpr auto facts = Schema::template policy<member>();
    template for (constexpr auto other : Schema::members) {
      if constexpr (member != other && facts.executable &&
                    Schema::template policy<other>().executable)
        if (facts.name == Schema::template policy<other>().name ||
            facts.upstream_name == Schema::template policy<other>().upstream_name ||
            facts.name == Schema::template policy<other>().upstream_name)
          return false;
    }
  }
  return true;
}.template operator()<RfdetrOutputSchema>());
/// Bound named output declarations by the count of nonsentinel roles.
inline constexpr std::size_t kMaximumNamedOutputRoles =
    mmltk::frameworks::reflection::enum_entries<RfdetrOutputRole>().size() - 1U;

/// Associates an artifact-specific tensor name with its semantic role.
struct RfdetrNamedOutputRole final {
  /// Graph binding name limited to 1,024 bytes.
  MMLTK_MAX_BYTES(1024U) std::string name;
  /// Meaning assigned to this output by the producer.
  RfdetrOutputRole role = RfdetrOutputRole::Unspecified;
  /// Order declared bindings by name then by role.
  auto operator<=>(const RfdetrNamedOutputRole&) const = default;
};
MMLTK_REFLECT_FIELDS(RfdetrNamedOutputRole)
}  // namespace mmltk::backend::models::rfdetr
