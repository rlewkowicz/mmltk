#pragma once
#include <algorithm>
#include <concepts>
#include <iomanip>
#include <ostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include "mmltk/frameworks/reflection/member_path.h"
#include "mmltk/frameworks/reflection/member_relation.h"
#include "binding_writer.h"
#include "value_emitter.h"
#include "controller/contracts/settings/gui_settings_states.h"
#include "controller/contracts/model/model.h"
#include "controller/contracts/model/model_selection.h"
#include "controller/contracts/model/model_selection_types.h"
#include "controller/contracts/settings/settings_projection.h"
#include "controller/contracts/workflow/view_state.h"
#include "controller/contracts/workflow/workflows.h"
#include "frameworks/reflection/reflection_metadata.h"

namespace mmltk::controller::browser::binding {
/// Determine whether model dialog metadata needs a settings field ID for a selection key member.
enum class ModelFieldStorage {
  /// Every relation supplies a constant, so the dialog omits this settings field ID.
  Constant,
  /// Store an optional field ID because only some relations read the value from settings.
  Optional,
  /// Every relation reads from settings and must supply a field ID.
  Required
};
/// Combine all selection relations at compile time to determine a destination's storage
/// requirement.
template <auto Destination>
inline constexpr auto model_field_storage = [] consteval {
  /// Canonical destination record used to compare accessor identities across workflows.
  using Key = contracts::ModelSelectionKey;
  bool constant = false, stored = false;
  contracts::ModelSelectionRelation::VisitRows([&]<class Row>(const auto&) {
    Row::key_relation::VisitMembers([&]<class Entry>() {
      if constexpr (reflect::accessor_member_identity<Key, Destination>() ==
                    reflect::accessor_member_identity<Key, Entry::destination>()) {
        if constexpr (requires { Entry::value; })
          constant = true;
        else
          stored = true;
      }
    });
  });
  return !stored    ? ModelFieldStorage::Constant
         : constant ? ModelFieldStorage::Optional
                    : ModelFieldStorage::Required;
}();

/// Visit stored key members with their Rust paths and whether a constant can replace the stored
/// value.
template <class Relation>
void visit_model_key_fields(auto visit) {
  Relation::key_relation::VisitMembers([&]<class Entry>() {
    constexpr auto storage = model_field_storage<Entry::destination>;
    if constexpr (storage != ModelFieldStorage::Constant) {
      const auto member = rust_member_path<contracts::ModelSelectionKey, Entry::destination>();
      visit.template operator()<Entry, storage == ModelFieldStorage::Optional>(member);
    }
  });
}

/// Emit a constant or transformed settings read. Reject source paths outside the selected settings
/// prefix.
template <class Entry, class Root>
void emit_model_key_value(std::ostream& output, const std::string_view root,
                          const std::string_view prefix = {}) {
  if constexpr (requires { Entry::value; }) {
    emit_catalog_value(output, Entry::value);
  } else {
    const auto path = rust_member_path<Root, Entry::source>();
    if (!path.starts_with(prefix))
      throw std::logic_error("model selection field is outside its owning settings");
    output << root << std::string_view(path).substr(prefix.size());
    if constexpr (std::same_as<typename Entry::transform,
                               contracts::ModelSelectionResolutionTransform>) {
      output << " as u32";
    } else {
      static_assert(
          std::same_as<typename Entry::transform, contracts::ModelSelectionTextTransform> ||
          std::same_as<typename Entry::transform, reflect::ExactMemberTransform>);
      output << ".clone()";
    }
  }
}

/// Project model workflow eligibility, key construction and selected settings fields from the
/// native relations.
template <class Settings>
void emit_model_selection(ApplicationBindingWriter& writer) {
  auto& output = writer.output();
  /// Resolve model selection policies and workflow declarations in their owning contract namespace.
  using namespace contracts;
  const auto support = [&](std::string_view function, auto allowed) {
    emit_feature_applicability<contracts::FeatureId>(writer, "module", function,
                                                     "model selection applicability", allowed);
  };
  constexpr auto preparation = reflection::reflected_workflow_policy<ModelSelectionRequest>();
  static_assert(preparation && preparation->valid());
  support("model_selection_supported", model_selection_workflow_supported);
  support("model_browse_supported", [](FeatureId workflow) {
    return std::ranges::any_of(kModelSelectionCompatibility, [&](const auto& row) {
      return row.workflow == workflow &&
             model_selection_source_allowed(row, ModelSelectionSource::Custom);
    });
  });
  support("model_preparation_supported",
          [&](FeatureId workflow) { return preparation->allows(workflow); });
  writer.define("module", "ModelSelectionFields", "canonical model key settings identities");
  output << "#[derive(Debug, Clone, Copy, PartialEq, Eq)]\npub struct ModelSelectionFields {\n";
  ApplicationBindingSection members;
  visit_model_key_fields<TrainWeightsModelSelection>([&]<class, bool optional>(
                                                         const std::string& member) {
    writer.define("struct ModelSelectionFields", member, "model selection destination " + member);
    output << "pub " << member << (optional ? ": Option<u64>,\n" : ": u64,\n");
    members << (optional ? "" : "Some(") << "self." << member << (optional ? "" : ")") << ',';
  });
  output
      << "}\nimpl ModelSelectionFields { pub fn all(&self) -> impl Iterator<Item = u64> + '_ { [";
  output << members.view() << "].into_iter().flatten() } }\n";
  writer.define("module", "MODEL_ARTIFACT_DIALOGS", "canonical model artifact dialogs");
  output << "#[derive(Debug, Clone, PartialEq)]\n";
  emit_metadata_struct(writer, "ModelArtifactDialogFact", "canonical model artifact dialogs",
                       {{"target", "ModelArtifactTarget"},
                        {"stable_field_id", "u64"},
                        {"key_fields", "ModelSelectionFields"},
                        {"field_path", "&'static str"},
                        {"dialog", "ModelArtifactDialog"}});
  output << "pub static MODEL_ARTIFACT_DIALOGS: &[ModelArtifactDialogFact] = &[\n";
  ModelSelectionRelation::VisitRows([&]<class Relation>(const auto& row) {
    static_assert(kUniqueMutableSettingsLeaf<Settings, Relation::artifact>);
    const auto stable_id = settings_field_stable_id(row.artifact_field_path);
    output << "ModelArtifactDialogFact { target: ModelArtifactTarget { stableid: " << stable_id
           << ", workflow: FeatureId::" << rust_variant(row.workflow)
           << ", input: ModelArtifactInputKind::" << rust_variant(row.input)
           << " }, stable_field_id: " << stable_id << ", key_fields: ModelSelectionFields {";
    visit_model_key_fields<Relation>([&]<class Entry, bool optional>(const std::string& member) {
      if constexpr (requires { Entry::value; }) {
        output << member << ": None,\n";
      } else {
        constexpr auto path = reflect::reflected_member_path<Settings, Entry::source>();
        output << member << ": " << (optional ? "Some(" : "")
               << settings_field_stable_id(path.view()) << (optional ? ")" : "") << ",\n";
      }
    });
    output << "}, field_path: " << std::quoted(row.artifact_field_path) << ", dialog: ";
    emit_catalog_value(
        output, ModelArtifactDialog{row.dialog_title, row.dialog_filter, row.dialog_pattern});
    output << " },\n";
  });
  output << "];\n";
  const auto emit_key = [&]<class Relation, class Root>(std::string_view root,
                                                        std::string_view prefix = {}) {
    Relation::key_relation::VisitMembers([&]<class Entry>() {
      output << rust_member_path<ModelSelectionKey, Entry::destination>() << ": ";
      emit_model_key_value<Entry, Root>(output, root, prefix);
      output << ",\n";
    });
  };
  const auto emit_projection = [&]<class Root>(std::string_view function) {
    writer.function(function, "canonical model selection projection")
        << "(settings: &" << rust_type<Root>();
    if constexpr (std::same_as<Root, Settings>)
      output << ", workflow: FeatureId) -> Option<ModelSettingsProjection> {\n";
    else
      output << ") -> ModelSettingsProjection {\n";
    output << "let mut result: Option<ModelSettingsProjection> = None;\n";
    ModelSelectionRelation::VisitRows<Root>([&]<class Relation>(const auto& row) {
      if constexpr (std::same_as<Root, Settings>)
        output << "if workflow == FeatureId::" << rust_variant(row.workflow) << " ";
      output << " {\nif result.is_none() { result = Some(ModelSettingsProjection { key: "
                "ModelSelectionKey {\n";
      emit_key.template operator()<Relation, Root>("settings.");
      output << "}, inspectiondevice: None, artifact: String::new(), compatible: false";
      output << " }); }\nif settings." << rust_member_path<Root, Relation::input>()
             << " == ModelArtifactInputKind::" << rust_variant(row.input)
             << " { let projection = result.as_mut().unwrap();\n";
      Relation::artifact_relation::VisitMembers([&]<class Entry>() {
        output << "projection." << rust_member_path<ModelSettingsProjection, Entry::destination>()
               << " = ";
        emit_model_key_value<Entry, Root>(output, "settings.");
        output << ";\n";
      });
      if constexpr (requires { Relation::inspection_device; })
        output << "projection.inspectiondevice = Some(settings."
               << rust_member_path<Root, Relation::inspection_device>() << ");\n";
      output << "projection.compatible = match projection.key.source { ";
      std::string_view separator;
      for (const auto source : reflect::enum_entries<ModelSelectionSource>()) {
        output << separator;
        emit_catalog_value(output, source.value);
        output << " => ";
        emit_catalog_value(output, model_selection_source_allowed(row, source.value));
        separator = ", ";
      }
      output << " };\n} }\n";
    });
    output << (std::same_as<Root, Settings> ? "result }\n" : "result.unwrap() }\n");
  };
  emit_projection.template operator()<Settings>("project_model_settings");
  emit_projection.template operator()<LiveModelSlot>("project_live_model_settings");
  writer.function("project_train_model_key", "canonical Train continuation selection identity")
      << "(train: &TrainViewState) -> ModelSelectionKey { ModelSelectionKey {\n";
  const auto train_prefix =
      rust_member_path<Settings, reflect::member_path<&GuiSettingsState::workflows,
                                                      &WorkflowSettingsState::train>>() +
      ".";
  emit_key.template operator()<TrainWeightsModelSelection, Settings>("train.", train_prefix);
  output << "} }\n";
}
}  // namespace mmltk::controller::browser::binding
