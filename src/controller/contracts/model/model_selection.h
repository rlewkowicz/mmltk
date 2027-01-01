#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <concepts>
#include <filesystem>
#include <meta>
#include <string>
#include <type_traits>
#include <utility>
#include <optional>
#include <span>
#include <string_view>
#include "mmltk/frameworks/reflection/materializer.h"
#include "mmltk/frameworks/reflection/member_path.h"
#include "mmltk/frameworks/reflection/member_relation.h"
#include "backend/models/catalog/artifacts.h"
#include "backend/models/rfdetr/contract/deployment.h"
#include "backend/models/rfdetr/contract/workflow_requests.h"
#include "controller/contracts/settings/gui_settings_states.h"
#include "controller/contracts/workflow/view_state.h"
#include "model_selection_types.h"
#include "controller/contracts/workflow/workflows.h"
#include "frameworks/reflection/field_policy.h"
#include "frameworks/reflection/record_projection.h"
#include "frameworks/reflection/reflected_field_policy.h"
#include "frameworks/reflection/reflection_metadata.h"

namespace mmltk::controller::contracts {
/// Use the model catalog's artifact kinds to select a workflow relation.
using mmltk::backend::models::catalog::ModelArtifactInputKind;

/// Permissions, destination and file-picker metadata for one workflow and input pair.
struct ModelSelectionCompatibility final {
  /// Stable catalog identifier borrowed from static storage.
  std::string_view key;
  /// Workflow whose settings receive the selection.
  FeatureId workflow = FeatureId::Train;
  /// Artifact format represented by this row.
  ModelArtifactInputKind input = ModelArtifactInputKind::None;
  /// Whether this format supports resolving preset weights.
  bool canonical_allowed = false;
  /// Whether a caller may supply its own file.
  bool custom_allowed = false;
  /// Reflected settings path that receives a custom artifact choice.
  std::string_view artifact_field_path;
  /// Prompt displayed when choosing a custom file.
  std::string_view dialog_title;
  /// Human-readable label for the accepted file types.
  std::string_view dialog_filter;
  /// Space-separated filename patterns offered by the picker.
  std::string_view dialog_pattern;
  /// Compare permissions, destination and all dialog metadata.
  constexpr bool operator==(const ModelSelectionCompatibility&) const noexcept = default;
};
MMLTK_REFLECT_FIELDS(ModelSelectionCompatibility)

/// Borrowed file-picker labels and patterns for a model format.
struct ModelArtifactDialog final {
  /// Prompt identifying the requested model artifact.
  std::string_view title;
  /// Display name of the file type filter.
  std::string_view filter;
  /// Glob patterns accepted by the model file picker.
  std::string_view pattern;
};
MMLTK_REFLECT_FIELDS(ModelArtifactDialog)

/// Return static picker metadata for the format, or empty views when no dialog applies.
[[nodiscard]] constexpr ModelArtifactDialog model_artifact_dialog(
    const ModelArtifactInputKind input) noexcept {
  switch (input) {
    case ModelArtifactInputKind::Weights:
      return {"Select custom model weights", "Weights", "*.pt *.pth *.ckpt *.safetensors"};
    case ModelArtifactInputKind::Onnx:
      return {"Select custom ONNX model", "ONNX files", "*.onnx"};
    case ModelArtifactInputKind::TensorRt:
      return {"Select custom TensorRT model", "TensorRT files", "*.engine *.trt"};
    case ModelArtifactInputKind::None:
      return {};
  }
  return {};
}

/// Build a custom-file row, borrowing its key and field path and supplying format-specific dialog
/// text.
[[nodiscard]] constexpr ModelSelectionCompatibility custom_model_compatibility(
    const std::string_view key, const FeatureId workflow, const ModelArtifactInputKind input,
    const bool canonical_allowed, const std::string_view artifact_field_path) noexcept {
  const auto dialog = model_artifact_dialog(input);
  return {
    key,          workflow,      input,          canonical_allowed, true, artifact_field_path,
    dialog.title, dialog.filter, dialog.pattern,
  };
}

/// Project a preset string or native filesystem path into owned selection text.
struct ModelSelectionTextTransform final {
  /// Allow only strings and filesystem paths as sources for a string destination.
  template <class Source, class Destination>
  [[nodiscard]] static consteval bool accepts() {
    return (std::same_as<std::remove_cvref_t<Source>, std::filesystem::path> ||
            std::same_as<std::remove_cvref_t<Source>, std::string>) &&
           std::same_as<std::remove_cvref_t<Destination>, std::string>;
  }

  /// Copy the string or native path spelling into the destination.
  template <class Destination, class Source>
  static void apply(Destination& destination, const Source& source) {
    static_assert(accepts<Source, Destination>());
    if constexpr (std::same_as<std::remove_cvref_t<Source>, std::filesystem::path>)
      destination = source.native();
    else
      destination = source;
  }
};

/// Convert the signed resolution stored in workflow settings to the unsigned selection field.
struct ModelSelectionResolutionTransform final {
  /// Require a signed 32-bit source and unsigned 32-bit destination.
  template <class Source, class Destination>
  [[nodiscard]] static consteval bool accepts() {
    return std::same_as<std::remove_cvref_t<Source>, std::int32_t> &&
           std::same_as<std::remove_cvref_t<Destination>, std::uint32_t>;
  }

  /// Cast the supplied resolution without range checking. Validate settings before projecting.
  template <class Destination, class Source>
  static constexpr void apply(Destination& destination, const Source& source) noexcept {
    static_assert(accepts<Source, Destination>());
    destination = static_cast<std::uint32_t>(source);
  }
};

/// Describe nested settings access using typed member paths.
using mmltk::frameworks::reflection::member_path;
/// Bind a settings source to a projected field with an optional conversion.
using mmltk::frameworks::reflection::MemberRelationEntry;

/// Compile-time mapping from one workflow's settings to its common key and selected artifact.
template <FeatureId Workflow, auto Source, auto Input, auto Preset, auto Resolution, auto Artifact,
          auto Layout, auto Scratch = false, class Root = GuiSettingsState>
struct ModelSelectionRelationRow {
  /// Feature fixed by this mapping and copied into each projected key.
  static constexpr FeatureId workflow = Workflow;
  /// Accessor selecting canonical or custom origin from settings.
  static constexpr auto source = Source;
  /// Accessor identifying the active artifact format.
  static constexpr auto input = Input;
  /// Accessor reading the requested model preset.
  static constexpr auto preset = Preset;
  /// Accessor reading the workflow's input size.
  static constexpr auto resolution = Resolution;
  /// Accessor reading the file slot for this format.
  static constexpr auto artifact = Artifact;
  /// Accessor reading the optional class-layout override.
  static constexpr auto class_layout = Layout;
  /// Reflected destination size used to require complete key coverage.
  static constexpr std::size_t key_field_count =
      frameworks::reflection::record_field_count<ModelSelectionKey>();
  /// Map a training flag or a fixed default into the initialization policy.
  using scratch_entry = std::conditional_t<
      std::same_as<decltype(Scratch), bool>,
      mmltk::frameworks::reflection::ConstantMemberRelationEntry<
          Scratch, member_path<&ModelSelectionKey::from_scratch>>,
      MemberRelationEntry<Scratch, member_path<&ModelSelectionKey::from_scratch>>>;
  /// Project the workflow's common selection identity independently of the file format.
  using key_relation = mmltk::frameworks::reflection::StaticMemberRelation<
      Root, ModelSelectionKey, key_field_count,
      frameworks::reflection::ConstantMemberRelationEntry<
          Workflow, member_path<&ModelSelectionKey::workflow>>,
      MemberRelationEntry<Source, member_path<&ModelSelectionKey::source>>,
      MemberRelationEntry<Input, member_path<&ModelSelectionKey::input>>,
      MemberRelationEntry<Preset, member_path<&ModelSelectionKey::preset>,
                          ModelSelectionTextTransform>,
      MemberRelationEntry<Resolution, member_path<&ModelSelectionKey::resolution>,
                          ModelSelectionResolutionTransform>,
      MemberRelationEntry<Layout, member_path<&ModelSelectionKey::class_layout_path>,
                          ModelSelectionTextTransform>,
      scratch_entry>;
  /// Copy the selected input slot into the draft artifact path.
  using artifact_relation = mmltk::frameworks::reflection::StaticMemberRelation<
      Root, ModelSettingsProjection, 1U,
      MemberRelationEntry<Artifact, member_path<&ModelSettingsProjection::artifact>,
                          ModelSelectionTextTransform>>;
  /// Compile-time settings path identifying this row's file-picker destination.
  inline static constexpr auto artifact_field_path =
      mmltk::frameworks::reflection::reflected_member_path<Root, Artifact>();

  /// Check both mappings and require exactly one assignment to every key field.
  [[nodiscard]] static consteval bool valid() {
    /// Use reflected member identities to count destination assignments.
    using namespace mmltk::frameworks::reflection;
    if (!key_relation::valid() || !artifact_relation::valid())
      return false;
    bool complete = true;
    visit_record_fields<ModelSelectionKey>([&]<class Field>(const auto&) {
      constexpr auto identity = accessor_member_identity<ModelSelectionKey, Field::pointer>();
      std::size_t matches = 0;
      key_relation::VisitMembers([&]<class Entry>() {
        matches += identity == accessor_member_identity<ModelSelectionKey, Entry::destination>();
      });
      complete &= matches == 1U;
    });
    return complete;
  }
};

/// Resolve typed accessors to stable names used by catalog consumers.
using mmltk::frameworks::reflection::reflected_member_path;

/// Project training weights with the training request's fresh-initialization setting.
struct TrainWeightsModelSelection final
    : ModelSelectionRelationRow<
          FeatureId::Train,
          member_path<&GuiSettingsState::workflows, &WorkflowSettingsState::train,
                      &TrainViewState::model_source>,
          member_path<&GuiSettingsState::workflows, &WorkflowSettingsState::train,
                      &TrainViewState::model_input>,
          member_path<&GuiSettingsState::workflows, &WorkflowSettingsState::train,
                      &TrainViewState::request,
                      &mmltk::backend::models::rfdetr::TrainRequest::preset_name>,
          member_path<&GuiSettingsState::workflows, &WorkflowSettingsState::train,
                      &TrainViewState::request,
                      &mmltk::backend::models::rfdetr::TrainRequest::resolution>,
          member_path<&GuiSettingsState::workflows, &WorkflowSettingsState::train,
                      &TrainViewState::request,
                      &mmltk::backend::models::rfdetr::TrainRequest::weights_path>,
          member_path<&GuiSettingsState::workflows, &WorkflowSettingsState::train,
                      &TrainViewState::request,
                      &mmltk::backend::models::rfdetr::TrainRequest::class_layout_path>,
          member_path<&GuiSettingsState::workflows, &WorkflowSettingsState::train,
                      &TrainViewState::request,
                      &mmltk::backend::models::rfdetr::TrainRequest::from_scratch>> {
  /// Editable training state supplying the model input slots.
  using view_type = TrainViewState;
  /// Training accepts the weights input category.
  inline static constexpr ModelArtifactInputKind input_kind = ModelArtifactInputKind::Weights;
  /// Allow canonical and custom weights, including training's JSON picker option.
  inline static constexpr ModelSelectionCompatibility compatibility = [] {
    auto result = custom_model_compatibility("train.weights", workflow, input_kind, true,
                                             artifact_field_path.view());
    result.dialog_pattern = "*.pt *.pth *.ckpt *.safetensors *.json";
    return result;
  }();
};
/// Use full settings paths for editable workflows and slot-relative paths for individual live
/// models.
template <class Root, auto View, auto... Members>
inline constexpr auto inference_member_path = [] {
  if constexpr (std::same_as<Root, GuiSettingsState>) {
    return member_path<&GuiSettingsState::workflows, View, Members...>;
  } else {
    static_assert(std::same_as<Root, LiveModelSlot> && View == &WorkflowSettingsState::live);
    return member_path<Members...>;
  }
}();

/// Default rule for model inputs that need no device-specific inspection.
template <class Root, auto View, class State, class Request, ModelArtifactInputKind Input>
struct ModelInspectionDevice {};

/// Expose the request device when inspecting TensorRT inputs with device selection.
template <class Root, auto View, class State, class Request>
  requires requires(Request request) { request.device_id; }
struct ModelInspectionDevice<Root, View, State, Request, ModelArtifactInputKind::TensorRt> {
  /// Typed path to the GPU ordinal used during engine inspection.
  inline static constexpr auto inspection_device =
      inference_member_path<Root, View, &State::request, &Request::device_id>;
};

/// Project validation, prediction or live model inputs from their shared request structure.
template <FeatureId Workflow, auto View, class State, class Request, auto Artifact,
          ModelArtifactInputKind Input, class Root = GuiSettingsState>
struct InferenceModelSelection final
    : ModelSelectionRelationRow<
          Workflow, inference_member_path<Root, View, &State::model_source>,
          inference_member_path<Root, View, &State::model_input>,
          inference_member_path<Root, View, &State::request, &Request::preset_name>,
          inference_member_path<Root, View, &State::request, &Request::resolution>,
          inference_member_path<Root, View, &State::request, Artifact>,
          inference_member_path<Root, View, &State::request, &Request::class_layout_path>, false,
          Root>,
      ModelInspectionDevice<Root, View, State, Request, Input> {
  /// Workflow state from which the model input slots are discovered.
  using view_type = State;
  /// Format associated with this inference artifact slot.
  inline static constexpr ModelArtifactInputKind input_kind = Input;
  /// Derive the catalog key and dialog destination from reflected paths. Only weights permit
  /// canonical sourcing.
  inline static constexpr auto compatibility = [] consteval {
    constexpr auto workflow_name =
        reflected_member_path<WorkflowSettingsState, member_path<View>>();
    constexpr auto artifact_name = reflected_member_path<Request, member_path<Artifact>>();
    static_assert(artifact_name.view().ends_with("_path"));
    const auto key = std::define_static_string(
        std::string{workflow_name.view()} + "." +
        std::string{artifact_name.view().substr(0, artifact_name.view().size() - 5)});
    return custom_model_compatibility(key, Workflow, Input,
                                      Input == ModelArtifactInputKind::Weights,
                                      InferenceModelSelection::artifact_field_path.view());
  }();
};

/// Project an export input from the export view's own model settings.
template <auto Artifact, ModelArtifactInputKind Kind>
struct ExportModelSelection final
    : ModelSelectionRelationRow<
          FeatureId::Export,
          member_path<&GuiSettingsState::workflows, &WorkflowSettingsState::export_state,
                      &ExportViewState::model_source>,
          member_path<&GuiSettingsState::workflows, &WorkflowSettingsState::export_state,
                      &ExportViewState::model_input>,
          member_path<&GuiSettingsState::workflows, &WorkflowSettingsState::export_state,
                      &ExportViewState::preset_name>,
          member_path<&GuiSettingsState::workflows, &WorkflowSettingsState::export_state,
                      &ExportViewState::model_resolution>,
          member_path<&GuiSettingsState::workflows, &WorkflowSettingsState::export_state, Artifact>,
          member_path<&GuiSettingsState::workflows, &WorkflowSettingsState::export_state,
                      &ExportViewState::class_layout_path>> {
  /// Editable export state supplying the source artifact.
  using view_type = ExportViewState;
  /// Export source format selected by the artifact slot.
  inline static constexpr ModelArtifactInputKind input_kind = Kind;
  /// Allow canonical weights and custom export inputs. Restrict the weights picker to .pt files.
  inline static constexpr ModelSelectionCompatibility compatibility = [] {
    constexpr bool weights = Kind == ModelArtifactInputKind::Weights;
    auto result =
        custom_model_compatibility(weights ? "export.weights" : "export.onnx", FeatureId::Export,
                                   Kind, weights, ExportModelSelection::artifact_field_path.view());
    if constexpr (weights)
      result.dialog_pattern = "*.pt";
    return result;
  }();
};

/// Define the workflow and input combinations available for model projection and catalog
/// generation.
struct ModelSelectionRelation final {
  /// Visit all model rows for global settings or just live inputs for a model slot.
  template <class Root = GuiSettingsState, class Visitor>
  static constexpr void VisitRows(Visitor&& visitor) {
    if constexpr (std::same_as<Root, GuiSettingsState>) {
      Visit<TrainWeightsModelSelection>(visitor);
      VisitInference<FeatureId::Validate, &WorkflowSettingsState::validate, Root>(visitor);
      VisitInference<FeatureId::Predict, &WorkflowSettingsState::predict, Root>(visitor);
    }
    VisitInference<FeatureId::Live, &WorkflowSettingsState::live, Root>(visitor);
    if constexpr (std::same_as<Root, GuiSettingsState>) {
      visit_model_inputs<ExportViewState>([&]<ModelArtifactInputKind Kind, auto, auto Slot>() {
        Visit<ExportModelSelection<Slot, Kind>>(visitor);
      });
    }
  }

private:
  /// Enumerate inference formats using the view's declared model inputs.
  template <FeatureId Workflow, auto View, class Root, class Visitor>
  static constexpr void VisitInference(Visitor& visitor) {
    /// Concrete workflow state reached through the selected view member.
    using State = std::remove_cvref_t<decltype(std::declval<WorkflowSettingsState>().*View)>;
    /// Inference request type supplying device and input paths.
    using Request = std::remove_cvref_t<decltype(std::declval<State>().request)>;
    visit_model_inputs<State>([&]<ModelArtifactInputKind Kind, auto, auto Slot>() {
      Visit<InferenceModelSelection<Workflow, View, State, Request, Slot, Kind, Root>>(visitor);
    });
  }

  /// Verify workflow, format and member mapping before handing a row to the visitor.
  template <class Row, class Visitor>
  static constexpr void Visit(Visitor& visitor) {
    static_assert(Row::workflow == Row::compatibility.workflow);
    static_assert(Row::input_kind == Row::compatibility.input);
    static_assert(Row::valid());
    visitor.template operator()<Row>(Row::compatibility);
  }
};

/// Static compatibility rows projected from the complete settings relation.
inline constexpr auto kModelSelectionCompatibility = [] {
  constexpr auto count = [] {
    std::size_t total{};
    ModelSelectionRelation::VisitRows([&]<class>(const auto&) { ++total; });
    return total;
  }();
  std::array<ModelSelectionCompatibility, count> rows{};
  std::size_t index = 0U;
  ModelSelectionRelation::VisitRows(
      [&]<class Row>(const ModelSelectionCompatibility& compatibility) {
        rows[index++] = compatibility;
      });
  return rows;
}();

/// Require the same key mapping within a workflow across formats, plus supported artifact slots.
template <class Root>
[[nodiscard]] consteval bool model_selection_rows_agree() {
  // The key relation type includes every source accessor, transform and
  // constant. Matching rows can differ only in artifact and inspection device.
  std::array<std::meta::info, kFeatureCount> keys{};
  bool valid = true;
  ModelSelectionRelation::VisitRows<Root>([&]<class Row>(const auto& row) {
    /// Underlying key relation compared across rows after removing alias differences.
    using Key = typename Row::key_relation;
    // Each row declares its own alias. Compare the underlying relation type.
    constexpr auto relation = std::meta::dealias(^^Key);
    auto& key = keys[static_cast<std::size_t>(Row::workflow)];
    if (key != std::meta::info{} && key != relation)
      valid = false;
    key = relation;
    bool present = false;
    visit_model_inputs<typename Row::view_type>(
        [&]<ModelArtifactInputKind Kind, auto, auto Slot>() {
          if constexpr (Row::input_kind == Kind) {
            static_assert(Slot == Row::artifact.terminal_member,
                          "the selected artifact must use its stored input slot");
            present = true;
          }
          bool supported = false;
          for (const auto& other : kModelSelectionCompatibility)
            supported |= other.workflow == row.workflow && other.input == Kind;
          valid &= supported;
        });
    valid &= present;
  });
  return valid;
}

/// Reject missing metadata, unsupported permissions, duplicate keys, repeated input pairs and
/// shared custom destinations.
[[nodiscard]] consteval bool model_selection_compatibility_catalog_is_valid() {
  for (std::size_t index = 0U; index < kModelSelectionCompatibility.size(); ++index) {
    const auto& row = kModelSelectionCompatibility[index];
    if (row.key.empty() || (!row.canonical_allowed && !row.custom_allowed) ||
        (row.canonical_allowed && row.input != ModelArtifactInputKind::Weights) ||
        row.input == ModelArtifactInputKind::None || row.artifact_field_path.empty() ||
        row.dialog_title.empty() || row.dialog_filter.empty() || row.dialog_pattern.empty()) {
      return false;
    }
    for (std::size_t sibling = index + 1U; sibling < kModelSelectionCompatibility.size();
         ++sibling) {
      const auto& other = kModelSelectionCompatibility[sibling];
      if (row.key == other.key || (row.workflow == other.workflow && row.input == other.input) ||
          (row.custom_allowed && other.custom_allowed &&
           row.artifact_field_path == other.artifact_field_path))
        return false;
    }
  }
  return true;
}

static_assert(model_selection_compatibility_catalog_is_valid());
static_assert(model_selection_rows_agree<GuiSettingsState>() &&
              model_selection_rows_agree<LiveModelSlot>());

/// Expose validated compatibility rows to the reflected catalog machinery.
struct ModelSelectionCompatibilityCatalog final {
  /// Description supplied for each supported workflow and format pair.
  using row_type = ModelSelectionCompatibility;
  /// Stable catalog name used to associate model options with compatibility metadata.
  static constexpr std::string_view identity = "model.selection.compatibility";
  /// Read-only view into the static compatibility table.
  static constexpr std::span<const row_type> rows{kModelSelectionCompatibility};

  /// Borrow the stable identifier from a catalog entry.
  [[nodiscard]] static constexpr std::string_view row_key(const row_type& row) noexcept {
    return row.key;
  }

  /// Validate the entire compatibility table during compilation.
  [[nodiscard]] static consteval bool valid() noexcept {
    return model_selection_compatibility_catalog_is_valid();
  }
};

/// Return a pointer into the static catalog or null for an unsupported workflow and format.
[[nodiscard]] constexpr const ModelSelectionCompatibility* find_model_selection_compatibility(
    const FeatureId workflow, const ModelArtifactInputKind input) noexcept {
  for (const auto& row : kModelSelectionCompatibility) {
    if (row.workflow == workflow && row.input == input)
      return &row;
  }
  return nullptr;
}

/// Apply the selected source permission, rejecting unknown source values.
[[nodiscard]] constexpr bool model_selection_source_allowed(
    const ModelSelectionCompatibility& compatibility, const ModelSelectionSource source) noexcept {
  switch (source) {
    case ModelSelectionSource::Canonical:
      return compatibility.canonical_allowed;
    case ModelSelectionSource::Custom:
      return compatibility.custom_allowed;
  }
  return false;
}

/// Check the source against the unique workflow and input row, rejecting absent combinations.
[[nodiscard]] constexpr bool model_selection_compatible(
    const FeatureId workflow, const ModelSelectionSource source,
    const ModelArtifactInputKind input) noexcept {
  const auto* compatibility = find_model_selection_compatibility(workflow, input);
  return compatibility != nullptr && model_selection_source_allowed(*compatibility, source);
}

/// Report whether the catalog provides any input for this workflow.
[[nodiscard]] constexpr bool model_selection_workflow_supported(const FeatureId workflow) noexcept {
  for (const auto& compatibility : kModelSelectionCompatibility) {
    if (compatibility.workflow == workflow)
      return true;
  }
  return false;
}

/// Visit once per workflow with match and permission flags. Unsupported formats retain only the
/// common draft key.
template <class Root, class Visitor>
constexpr void visit_selected_models(const Root& settings, Visitor&& visitor) {
  ModelSelectionRelation::VisitRows<Root>([&]<class Row>(const ModelSelectionCompatibility& row) {
    const auto input = Row::input(settings);
    const bool matches = row.input == input;
    if (!matches) {
      constexpr bool first = [] {
        for (const auto& candidate : kModelSelectionCompatibility)
          if (candidate.workflow == Row::workflow)
            return candidate.input == Row::input_kind;
        return false;
      }();
      if constexpr (!first)
        return;
      if (find_model_selection_compatibility(Row::workflow, input))
        return;
    }
    visitor.template operator()<Row>(
        matches, matches && model_selection_source_allowed(row, Row::source(settings)));
  });
}

/// Project a draft for a represented workflow. An unmatched input omits artifact and device, and an
/// absent workflow returns no value.
template <class Root>
[[nodiscard]] inline std::optional<ModelSettingsProjection> model_settings_projection(
    const Root& settings, const FeatureId workflow) {
  std::optional<ModelSettingsProjection> result;
  visit_selected_models(settings, [&]<class Row>(bool matches, bool compatible) {
    if (Row::workflow != workflow)
      return;
    result.emplace();
    Row::key_relation::Project(settings, result->key);
    if (!matches)
      return;
    Row::artifact_relation::Project(settings, *result);
    if constexpr (requires { Row::inspection_device(settings); })
      result->inspection_device = Row::inspection_device(settings);
    result->compatible = compatible;
  });
  return result;
}

/// Project the live draft using paths relative to the supplied slot.
[[nodiscard]] inline ModelSettingsProjection live_model_settings_projection(
    const LiveModelSlot& slot) {
  return model_settings_projection(slot, FeatureId::Live).value();
}

/// Live draft paired with the runtime and deployment settings that affect execution.
struct LiveModelSelection final {
  /// Projected model settings from the individual live slot.
  ModelSettingsProjection selection{};
  /// Inference artifact family requested for this slot.
  backend::models::rfdetr::InferenceArtifactKind engine{};
  /// Optional deployment build requested by the live inference settings.
  std::optional<backend::models::rfdetr::DeploymentBuild> deployment;
  /// Compare the draft, engine choice and deployment requirements.
  bool operator==(const LiveModelSelection&) const = default;
};
MMLTK_REFLECT_FIELDS(LiveModelSelection)

/// Snapshot a live slot's model choice and execution settings without admitting the model.
[[nodiscard]] inline LiveModelSelection live_model_selection(const LiveModelSlot& slot) {
  return {live_model_settings_projection(slot), slot.engine, slot.request.deployment};
}
}  // namespace mmltk::controller::contracts
