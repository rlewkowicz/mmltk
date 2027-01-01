#pragma once
#include <algorithm>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <map>
#include <ostream>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>
#include "mmltk/frameworks/reflection/member_path.h"
#include "backend/data/loading/data_loading_options.h"
#include "backend/media/capture/capture_selection.h"
#include "backend/models/rfdetr/contract/deployment.h"
#include "authoring_emitter.h"
#include "binding_writer.h"
#include "catalog_emitter.h"
#include "settings_access_emitter.h"
#include "value_emitter.h"
#include "controller/browser/schema/value_schema.h"
#include "controller/contracts/settings/gui_settings_states.h"
#include "controller/contracts/settings/settings_commands.h"
#include "controller/contracts/settings/settings_projection.h"
#include "controller/contracts/settings/settings_vocabulary.h"
#include "controller/contracts/workflow/source_selection.h"
#include "controller/contracts/workflow/workflow_output.h"
#include "controller/contracts/workflow/workflows.h"
#include "frameworks/gpu/image/image_geometry.h"
#include "frameworks/reflection/record_projection.h"
#include "frameworks/reflection/reflected_field_policy.h"
#include "frameworks/reflection/reflection_metadata.h"
#include "frameworks/serialization/reflected_cbor.h"

namespace mmltk::controller::browser::binding {
/// Generate typed settings reads, edits, workflow bindings and catalog associations from the
/// reflected leaves.
template <class Schema>
class ApplicationSettingsEmitter final {
  /// Canonical root for resolving paths shared by the settings projections.
  using Settings = typename Schema::settings_type;
  /// Shared name registry that rejects clashes across emitted sections.
  ApplicationBindingWriter& writer;
  /// Borrowed destination for completed Rust settings code.
  std::ostream& output_;

  /// One path component with enough information to traverse an optional parent.
  struct SettingsAncestor final {
    /// Rust member spelling relative to the preceding parent.
    std::string member;
    /// Default-construction expression for an editable optional record, empty for ordinary parents.
    std::string create;
    /// Require both the member and its creation policy to match when grouping fields.
    bool operator==(const SettingsAncestor&) const = default;
  };

  /// Return the generated construction expression for an optional settings record, otherwise an
  /// empty string.
  template <class Field>
  static std::string SettingsRecordDefault() {
    if constexpr (contracts::settings_vocabulary::editable_optional_record_v<Field>)
      return "default_" + rust_relation_identifier(rust_type<typename Field::value_type>()) +
             "().expect(\"native settings default\")";
    else
      return {};
  }

  /// Collect parent names and optional initialization expressions in path order.
  template <class Fact>
  static std::vector<SettingsAncestor> SettingsAncestors(const Fact&) {
    std::vector<SettingsAncestor> ancestors;
    Fact::field::VisitAncestors([&]<class Parent>() {
      ancestors.push_back(
          {rust_identifier(reflect::materialized_member_name<Parent::pointer>(), false),
           SettingsRecordDefault<typename Parent::member_type>()});
    });
    return ancestors;
  }
  /// Choose how a generated accessor handles a missing optional parent.
  enum class ParentAccess {
    /// Read from a temporary default without modifying absent settings.
    Read,
    /// Insert the native default into absent records before applying an edit.
    Write,
    /// Return no value if any parent along the borrowed path is absent.
    Borrow
  };

  /// Build a parent expression for the selected access mode, emitting local fallback bindings as
  /// needed.
  std::string EmitSettingsParent(const std::vector<SettingsAncestor>& ancestors,
                                 ParentAccess access) {
    std::string parent = "state";
    for (const auto& ancestor : ancestors) {
      parent += "." + ancestor.member;
      if (ancestor.create.empty())
        continue;
      switch (access) {
        case ParentAccess::Write:
          parent += ".get_or_insert_with(|| " + ancestor.create + ")";
          break;
        case ParentAccess::Borrow:
          parent += ".as_ref()?";
          break;
        case ParentAccess::Read:
          output_ << "let fallback; let parent = match " << parent
                  << ".as_ref() { Some(value) => value, None => { fallback = " << ancestor.create
                  << "; &fallback } };\n";
          parent = "parent";
          break;
      }
    }
    return parent;
  }

  /// Represent optional records by presence and transfer scalar or cloned values into owned
  /// settings output.
  template <class Field>
  static std::string OwnedSetting(std::string expression) {
    if constexpr (contracts::settings_vocabulary::editable_optional_record_v<Field>)
      return expression + ".is_some()";
    else if constexpr (std::is_enum_v<reflect::OptionalValueT<Field>> ||
                       std::is_arithmetic_v<reflect::OptionalValueT<Field>>)
      return expression;
    else
      return expression + ".clone()";
  }

  /// Emit a workflow field with its current value, path-specific constraint and edit function.
  void EmitWorkflowSettingsField(const std::string& value, const std::string_view path) {
    const auto leaf = rust_identifier(path, false);
    output_ << "WorkflowSettingsField { value: " << value << ", constraint: constraint_" << leaf
            << "(), edit: edit_" << leaf << " }";
  }

  /// Project prediction source choices and typed string accessors from the declared source paths.
  void EmitPredictionSourceBinding() {
    /// Use the native source selection visitors to keep supported kinds and fields aligned.
    using namespace contracts;
    const auto source = native_source<SourceSelectionState>();
    writer.define("module", "PREDICTION_SOURCE_KINDS", source);
    writer.define("module", "prediction_source_field", source);
    output_ << "pub const PREDICTION_SOURCE_KINDS: &[SourceKind] = &[";
    visit_prediction_source_fields(
        [&]<SourceKind Kind, auto>() { output_ << "SourceKind::" << rust_variant(Kind) << ","; });
    output_ << "];\npub fn prediction_source_field(state: &GuiSettingsState, kind: SourceKind) -> "
               "Option<WorkflowSettingsField<String, &str>> { match kind {\n";
    visit_prediction_source_settings([&]<SourceKind Kind, auto path>() {
      constexpr auto name = reflect::reflected_member_path<GuiSettingsState, path>();
      output_ << "SourceKind::" << rust_variant(Kind) << " => Some(";
      EmitWorkflowSettingsField("&state." + rust_member_path<GuiSettingsState, path>(),
                                name.view());
      output_ << "),\n";
    });
    output_ << "_ => None, } }\n";
  }

  /// Workflow identity indexing each available group of settings paths.
  using Feature = contracts::FeatureId;
  /// Select the lifetime and ownership of values in a generated workflow group.
  enum class DraftAccess {
    /// Build an owned group with default values for absent parents.
    Copy,
    /// Expose optional references into an optional borrowed settings state.
    BorrowOptional
  };

  /// Gather all members of a workflow group beneath one common parent.
  struct GroupPaths {
    /// Shared parent chain required across the group's fields.
    std::vector<SettingsAncestor> ancestors;
    /// Map generated local member names to their complete native paths.
    std::map<std::string, std::string> leaves;
  };

  /// Accumulate the schema evidence for generating one typed workflow accessor.
  template <class Group>
  struct WorkflowBinding {
    /// Name reserved for the generated group struct.
    std::string binding;
    /// Borrowed name of the workflow lookup function.
    std::string_view function;
    /// Control whether lookup copies values or borrows optional entries.
    DraftAccess access = DraftAccess::Copy;
    /// Discovered parent and member paths partitioned by workflow.
    std::map<Feature, GroupPaths> paths{};
    /// First immutable or ambiguous field diagnostic to report during emission.
    std::string error{};
  };

  /// Collect mutable leaves in one traversal and require a consistent, unambiguous parent per
  /// feature before emitting each group.
  template <class... Groups>
  void EmitWorkflowBindings(WorkflowBinding<Groups>... groups) {
    Schema::VisitApplicationSettingsLeaves([&]<class Owner, class Declaration, class Member>(
                                               const auto& fact) {
      auto collect = [&]<class Group>(WorkflowBinding<Group>& spec) {
        if constexpr (std::is_base_of_v<Owner, Group>) {
          if (!spec.error.empty())
            return;
          if (!fact.mutable_leaf) {
            spec.error = "immutable " + spec.binding + " setting: " + std::string(fact.path);
            return;
          }
          const auto member =
              rust_identifier(reflect::materialized_member_name<Declaration::pointer>(), false);
          const auto ancestors = SettingsAncestors(fact);
          for (std::size_t i = 0; i < fact.workflows.count; ++i) {
            auto& group = spec.paths[fact.workflows.workflows[i]];
            if (group.leaves.empty())
              group.ancestors = ancestors;
            if (group.ancestors != ancestors || !group.leaves.emplace(member, fact.path).second) {
              spec.error = "ambiguous " + spec.binding + " setting: " + std::string(fact.path);
              return;
            }
          }
        }
      };
      (collect(groups), ...);
    });
    (EmitWorkflowSettingsBinding(groups), ...);
  }

  /// Write the draft group and its feature lookup. Reject incomplete groups and propagate
  /// collection errors.
  template <class Group>
  void EmitWorkflowSettingsBinding(const WorkflowBinding<Group>& spec) {
    const auto& [binding, function, access, paths, error] = spec;
    const bool borrowed = access == DraftAccess::BorrowOptional;
    const auto source = native_source<Group>();
    writer.define("module", binding, source);
    writer.define("module", function, source);
    output_ << "pub struct " << binding << (borrowed ? "<'a>" : "") << " {\n";
    visit_rust_fields<Group>([&]<class Field, class>(const auto& fact, const std::string& member) {
      writer.define("struct " + binding, member, fact.member_name);
      const auto type = rust_type<contracts::settings_vocabulary::settings_leaf_type<Field>>();
      output_ << "pub " << member << ": WorkflowSettingsField<" << type;
      if (borrowed)
        output_ << ", Option<&'a " << type << ">";
      output_ << ">,\n";
    });
    output_ << "}\npub fn " << function << "(feature: FeatureId, state: "
            << (borrowed ? "Option<&GuiSettingsState>" : "&GuiSettingsState") << ") -> Option<"
            << binding << (borrowed ? "<'_>" : "") << "> { match feature {\n";
    if (!error.empty())
      throw std::logic_error(error);
    for (const auto& [feature, group] : paths) {
      const auto name = rust_variant(feature);
      if (group.leaves.size() != reflect::record_field_count<Group>())
        throw std::logic_error("incomplete " + binding + " settings for " + name);
      output_ << "FeatureId::" << name << " => {\n";
      const auto parent =
          EmitSettingsParent(group.ancestors, borrowed ? ParentAccess::Borrow : ParentAccess::Read);
      if (borrowed)
        output_ << "let group = state.and_then(|state| Some(&" << parent << "));\n";
      else
        output_ << "let group = &" << parent << ";\n";
      output_ << "Some(" << binding << " {\n";
      visit_rust_fields<Group>([&]<class Field, class>(const auto&, const std::string& member) {
        const auto value = borrowed ? "group.map(|group| &group." + member + ")"
                                    : OwnedSetting<Field>("group." + member);
        output_ << member << ": ";
        EmitWorkflowSettingsField(value, group.leaves.at(member));
        output_ << ",\n";
      });
      output_ << "}) },\n";
    }
    output_ << "_ => None } }\n"
            << "impl " << binding << (borrowed ? "<'_>" : "") << " {\n";
    emit_feature_applicability<contracts::FeatureId>(
        writer, "impl " + binding, "supports", source,
        [&](Feature workflow) { return paths.contains(workflow); });
    output_ << "}\n";
    if constexpr (std::same_as<Group, backend::media::capture::CaptureSelection>) {
      writer.define("module", "CLEAN_CAPTURE_ORDERS", "validated capture channel orders");
      output_ << "pub const CLEAN_CAPTURE_ORDERS: &[SourceChannels] = &[";
      for (const auto& order : reflect::enum_entries<frameworks::gpu::SourceChannels>())
        if (backend::media::capture::CaptureSelection{.clean_order = order.value}.valid_order())
          output_ << "SourceChannels::" << rust_identifier(order.name, true) << ",";
      output_ << "];\n";
    }
  }

  /// Allow a direct draft edit only for mutable leaves outside relation-managed groups.
  [[nodiscard]] static bool SettingsDraftWritable(const contracts::SettingsLeafFact& field,
                                                  const std::set<std::uint64_t>& grouped) {
    return field.mutable_leaf && !grouped.contains(field.stable_id);
  }

  /// Emit workflow owners and typed field descriptors while collecting associated file dialogs.
  void EmitSettingsAccessors(const std::set<std::uint64_t>& grouped,
                             ApplicationBindingSection& dialogs) {
    /// Enumerate all feature identities so each generated draft carries its workflow owner.
    using contracts::FeatureId;
    /// Identify optional records whose editable value is their presence.
    namespace vocabulary = contracts::settings_vocabulary;
    writer.define("module", "settings_access", "generated settings accessors");
    writer.define("module", "settings_binding", "settings draft owner");
    writer.define("module", "SettingsChange", "typed settings update");
    output_ << "pub mod settings_access {\n"
               "use super::{FeatureId,settings_binding};\n"
               "pub use super::settings_binding::{BoundField,Draft,FieldEdit,Workflow};\n";
    for (const auto entry : reflect::enum_entries<FeatureId>()) {
      const auto name = rust_identifier(entry.name, true);
      writer.define("settings_access", name + "Owner", entry.name);
      writer.define("settings_access", name + "Draft", entry.name);
      output_ << "#[derive(Debug, Clone, Copy)]\npub struct " << name << "Owner;\n"
              << "impl settings_binding::Workflow for " << name
              << "Owner { const FEATURE: FeatureId = FeatureId::" << name << "; }\n"
              << "pub type " << name << "Draft<'a> = settings_binding::Draft<'a," << name
              << "Owner>;\n";
    }
    SettingsAccessorModules modules(writer);
    std::size_t dialog_index = 0U;
    Schema::VisitApplicationSettingsLeaves([&]<class Owner, class Declaration, class Member>(
                                               const auto& fact) {
      modules.Open(fact.path);
      /// Declared native storage distinguished from the exposed Rust field value.
      using Storage = typename Declaration::member_type;
      constexpr bool presence = vocabulary::editable_optional_record_v<Storage>;
      const auto ancestors = SettingsAncestors(fact);
      const auto member =
          "." + rust_identifier(reflect::materialized_member_name<Declaration::pointer>(), false);
      const auto borrowed = EmitSettingsParent(ancestors, ParentAccess::Borrow) + member;
      const auto type = rust_type<Member>();
      const auto suffix = rust_identifier(fact.path, false);
      const bool writable = SettingsDraftWritable(fact, grouped);
      const auto descriptor = "settings_binding::Field<" + type + "," +
                              std::to_string(fact.stable_id) + "," + (writable ? "true" : "false") +
                              ">";
      output_ << "use crate::generated::*;\n"
              << "pub const FIELD: " << descriptor
              << " = settings_binding::Field { id: " << fact.stable_id
              << ", leaf: &SETTINGS_LEAVES[" << fact.ordinal << "], constraint: constraint_"
              << suffix << "(), dialog: ";
      if (fact.file_dialog) {
        const auto& dialog = *fact.file_dialog;
        output_ << "Some(&FILE_DIALOGS[" << dialog_index++ << "])";
        dialogs << "FileDialogFact { stable_field_id: " << fact.stable_id << ", title: \""
                << dialog.title << "\", filter: \"" << dialog.filter << "\", pattern: \""
                << dialog.pattern << "\", field_path: \"" << fact.path << "\", workflows: ";
        emit_workflows(dialogs, fact.workflows);
        dialogs << ", mode: FileDialogMode::" << rust_variant(dialog.mode) << " },\n";
      } else {
        output_ << "None";
      }
      output_ << ", access: settings_binding::Access { default: default_" << suffix
              << ", read: |state| Some(";
      if constexpr (presence)
        output_ << "if " << borrowed << ".is_some() { &true } else { &false }";
      else
        output_ << "&" << borrowed;
      output_ << "), fallback: ";
      if (std::ranges::any_of(ancestors,
                              [](const auto& ancestor) { return !ancestor.create.empty(); })) {
        output_ << "Some(|state| { ";
        const auto parent = EmitSettingsParent(ancestors, ParentAccess::Read);
        output_ << OwnedSetting<Storage>(parent + member) << " })";
      } else {
        output_ << "None";
      }
      output_ << ", present: ";
      if constexpr (presence)
        output_ << "|enabled| *enabled";
      else if constexpr (schema::Optional<Storage>::value)
        output_ << "Option::is_some";
      else
        output_ << "|_| true";
      output_ << ", prepare: |value| { ";
      emit_constraint<Member>(output_, "value", fact.constraint);
      output_ << "Ok(SettingsFieldValue::" << rust_identifier(type, true) << "(value)) } } };\n";
      for (std::size_t index = 0U; index < fact.workflows.count; ++index) {
        const auto owner = rust_variant(fact.workflows.workflows[index]);
        output_ << "impl settings_binding::Allows<settings_access::" << owner << "Owner> for "
                << descriptor << " {}\n";
      }
    });
    modules.Close();
    output_ << "}\n";
  }

  /// Generate settings field dispatch, constraints, edit operations and authoring policies.
  void EmitSettingsHelpers(auto& types, const std::set<contracts::FeatureId>& execution_owners,
                           const std::set<std::uint64_t>& grouped) {
    writer.define("module", "EXECUTION_SETTINGS_OWNERS", "reflected execution input owners");
    writer.define("module", "ExecutionSettingsMask", "reflected execution input mask");
    output_ << "pub const EXECUTION_SETTINGS_OWNERS: [FeatureId; " << execution_owners.size()
            << "] = [\n";
    for (const auto owner : execution_owners)
      output_ << "FeatureId::" << rust_variant(owner) << ",\n";
    output_ << "];\npub type ExecutionSettingsMask = [bool; EXECUTION_SETTINGS_OWNERS.len()];\n";
    std::map<contracts::FeatureId, std::string> execution_slots;
    for (const auto owner : execution_owners) {
      const auto slot = rust_constant_identifier(reflect::enum_name(owner)) + "_EXECUTION_SLOT";
      writer.define("module", slot,
                    "reflected execution input " + std::string(reflect::enum_name(owner)));
      output_ << "pub const " << slot << ": usize = " << execution_slots.size() << ";\n";
      execution_slots.emplace(owner, slot);
    }
    emit_training_policy(writer);
    writer.define("impl SettingsLeafFact", "constraint", "settings constraint projection");
    writer.define("module", "SETTINGS_LEAVES", "generated settings-leaf metadata");
    emit_budget(writer, "SETTINGS_UPDATE_CAPACITY", contracts::kMaxSettingsUpdates,
                "generated settings update capacity");
    emit_budget(writer, "SETTINGS_EDIT_CAPACITY",
                contracts::settings_vocabulary::mutable_leaf_count<Settings>(),
                "generated settings edit capacity");
    output_ << "#[derive(Debug, Clone, Copy, PartialEq)]\n";
    emit_metadata_struct(writer, "SettingsLeafFact", "generated settings-leaf metadata",
                         {{"stable_field_id", "u64"},
                          {"path", "&'static str"},
                          {"owner", "&'static str"},
                          {"member", "&'static str"},
                          {"mutable_leaf", "bool"},
                          {"execution_slot", "Option<usize>"},
                          {"workflows", "&'static [FeatureId]"},
                          {"catalog_provider", "Option<&'static str>"},
                          {"has_file_dialog", "bool"},
                          {.constraints = ConstraintNames::Settings}});
    output_ << "#[derive(Debug, Clone, Copy, PartialEq)]\n";
    emit_metadata_struct(writer, "SettingsLeafConstraint", "generated typed settings constraint",
                         {{"stable_field_id", "u64"}, {.constraints = ConstraintNames::Settings}});
    output_ << "impl SettingsLeafFact { pub const fn constraint(&self) -> SettingsLeafConstraint { "
               "SettingsLeafConstraint { "
               "stable_field_id: self.stable_field_id";
    emit_constraint_copy(output_);
    output_ << " } } }\n"
               "pub static SETTINGS_LEAVES: &[SettingsLeafFact] = &[\n";
    Schema::VisitApplicationSettingsLeaves([&]<class Owner, class Declaration, class Member>(
                                               const contracts::SettingsLeafFact& fact) {
      output_ << "SettingsLeafFact { stable_field_id: " << fact.stable_id << ", path: \""
              << fact.path << "\", owner: \""
              << frameworks::serialization::reflected_schema_type_name<Owner>() << "\", member: \""
              << reflect::materialized_member_name<Declaration::pointer>()
              << "\", mutable_leaf: " << (fact.mutable_leaf ? "true" : "false") << ", workflows: ";
      emit_workflows(output_, fact.workflows);
      output_ << ", execution_slot: ";
      if (fact.execution_input)
        output_ << "Some(" << execution_slots.at(fact.workflows.workflows[0]) << ")";
      else
        output_ << "None";
      output_ << ", catalog_provider: ";
      if (fact.catalog_provider.empty())
        output_ << "None";
      else
        output_ << "Some(\"" << fact.catalog_provider << "\")";
      output_ << ", has_file_dialog: " << (fact.file_dialog ? "true" : "false") << ", ";
      emit_constraint_fields(output_, fact.constraint, ConstraintNames::Settings);
      output_ << " },\n";
    });
    output_ << "];\n";
    writer.define("module", "SettingsFieldValue", "generated settings identity value");
    writer.define("module", "SettingsFieldApplyError", "generated settings identity error");
    writer.define("module", "read_settings_field", "generated settings identity read");
    writer.define("module", "apply_settings_field", "generated settings identity apply");
    std::map<std::string, std::string> settings_value_variants;
    Schema::VisitApplicationSettingsLeaves(
        [&]<class Owner, class Declaration, class Member>(const auto&) {
          types.template EmitType<Member>();
          const auto [entry, inserted] = settings_value_variants.try_emplace(rust_type<Member>());
          if (inserted)
            entry->second = rust_identifier(entry->first, true);
        });
    output_ << "#[derive(Debug, Clone, PartialEq)]\npub enum SettingsFieldValue {\n";
    for (const auto& [type, variant] : settings_value_variants) {
      writer.define("enum SettingsFieldValue", variant, type);
      output_ << "    " << variant << "(" << type << "),\n";
    }
    const auto settings_type = rust_type<Settings>();
    output_ << "}\n#[derive(Debug, Clone, Copy, PartialEq, Eq)]\n"
               "pub enum SettingsFieldApplyError { UnknownField, ImmutableField, TypeMismatch }\n"
            << "pub fn read_settings_field(state: &" << settings_type
            << ", stable_field_id: u64) "
               "-> Result<SettingsFieldValue, SettingsFieldApplyError> { match stable_field_id {\n";
    ApplicationBindingSection apply, edits;
    Schema::VisitApplicationSettingsLeaves([&]<class Owner, class Declaration, class Member>(
                                               const auto& fact) {
      const auto type = rust_type<Member>();
      const auto& variant = settings_value_variants.at(type);
      const auto field = settings_accessor(fact.path);
      output_ << fact.stable_id << " => Ok(SettingsFieldValue::" << variant << "(" << field
              << ".access.value(Some(state)).into_owned())),\n";
      apply << fact.stable_id << " => ";
      const auto suffix = rust_identifier(fact.path, false);
      const bool writable = SettingsDraftWritable(fact, grouped);
      if (!writable)
        apply << "Err(SettingsFieldApplyError::ImmutableField),\n";
      else
        apply << "match value { SettingsFieldValue::" << variant << "(typed) => Ok(edit_" << suffix
              << "(state, typed)), _ => Err(SettingsFieldApplyError::TypeMismatch) },\n";
      const auto constraint_function = "constraint_" + suffix;
      writer.define("module", constraint_function, "settings constraint " + std::string(fact.path));
      edits << "pub const fn " << constraint_function
            << "() -> SettingsLeafConstraint { SETTINGS_LEAVES[" << fact.ordinal
            << "].constraint() }\n";
      if (!fact.mutable_leaf)
        return;
      const auto function = "update_" + suffix;
      writer.define("module", function, "settings leaf " + std::string(fact.path));
      edits << "pub fn " << function << "(value: " << type << ") -> SettingsValueUpdate { " << field
            << ".change(value).into_wire() }\n";
      if (!writable)
        return;
      const auto edit_function = "edit_" + suffix;
      writer.define("module", edit_function, "settings draft leaf " + std::string(fact.path));
      edits << "pub fn " << edit_function << "(state: &mut " << settings_type << ", value: " << type
            << ") -> SettingsChange { ";
      const auto parent = EmitSettingsParent(SettingsAncestors(fact), ParentAccess::Write);
      const auto target =
          parent + "." +
          rust_identifier(reflect::materialized_member_name<Declaration::pointer>(), false);
      /// Storage type that determines whether an edit updates a value or changes optional presence.
      using Storage = typename Declaration::member_type;
      if constexpr (contracts::settings_vocabulary::editable_optional_record_v<Storage>)
        edits << "let slot = &mut " << target << "; if value { slot.get_or_insert_with(|| "
              << SettingsRecordDefault<Storage>() << "); } else { *slot = None; } ";
      else
        edits << target << " = " << OwnedSetting<Storage>("value") << "; ";
      edits << field << ".change(value) }\n";
    });
    constexpr std::string_view unknown = "_ => Err(SettingsFieldApplyError::UnknownField), } }\n";
    output_ << unknown << "pub fn apply_settings_field(state: &mut " << settings_type
            << ", stable_field_id: u64, "
               "value: SettingsFieldValue) -> Result<SettingsChange, SettingsFieldApplyError> {\n"
               "match stable_field_id {\n"
            << apply.view() << unknown << edits.view();
    emit_authoring_policy(writer);
  }

public:
  /// Bind a shared writer for the duration of settings generation.
  explicit ApplicationSettingsEmitter(ApplicationBindingWriter& target)
      : writer(target), output_(target.output()) {}

  /// Emit settings and catalog bindings, rejecting execution inputs without one unambiguous
  /// workflow owner.
  void Emit(auto& types) {
    std::set<contracts::FeatureId> execution_owners;
    Schema::VisitApplicationSettingsLeaves(
        [&]<class Owner, class Declaration, class Member>(const auto& fact) {
          if (fact.execution_input) {
            if (fact.workflows.count != 1U)
              throw std::logic_error("execution input must belong to one workflow: " +
                                     std::string(fact.path));
            execution_owners.insert(fact.workflows.workflows[0]);
          }
          /// Inspect optional record storage to emit its native default constructor.
          using Storage = typename Declaration::member_type;
          if constexpr (contracts::settings_vocabulary::editable_optional_record_v<Storage>)
            emit_authoring_default<typename Storage::value_type>(writer);
        });
    ApplicationCatalogEmitter<Schema> catalogs(writer);
    const auto grouped = catalogs.EmitSettingsRelations();
    EmitSettingsHelpers(types, execution_owners, grouped);
    ApplicationBindingSection dialogs;
    EmitSettingsAccessors(grouped, dialogs);
    emit_metadata_struct(writer, "WorkflowSettingsField", "reflected workflow settings field",
                         {{"value", "V"},
                          {"constraint", "SettingsLeafConstraint"},
                          {"edit", "fn(&mut GuiSettingsState, T) -> SettingsChange"}},
                         "<T, V = T>");
    EmitPredictionSourceBinding();
    /// Supply deployment, build and calibration group declarations to workflow binding generation.
    namespace rf = backend::models::rfdetr;
    EmitWorkflowBindings(
        WorkflowBinding<backend::media::capture::CaptureSelection>{"CaptureBinding",
                                                                   "capture_binding"},
        WorkflowBinding<backend::data::DataLoadingOptions>{"DataLoadingBinding",
                                                           "data_loading_binding"},
        WorkflowBinding<contracts::WorkflowOutputSelection>{
          "WorkflowOutputBinding", "workflow_output_binding", DraftAccess::BorrowOptional},
        WorkflowBinding<rf::OptionalDeploymentRequest>{"DeploymentEnabledBinding",
                                                       "deployment_enabled_binding"},
        WorkflowBinding<rf::DeploymentBuild>{"DeploymentBuildBinding", "deployment_build_binding"},
        WorkflowBinding<rf::DeploymentCalibration>{"CalibrationBinding", "calibration_binding"});
    catalogs.EmitCatalogs(dialogs.view());
  }
};
}  // namespace mmltk::controller::browser::binding
