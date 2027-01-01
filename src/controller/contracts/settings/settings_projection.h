#pragma once
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <meta>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>
#include "mmltk/frameworks/reflection/member_path.h"
#include "mmltk/frameworks/reflection/member_relation.h"
#include "backend/models/rfdetr/contract/deployment.h"
#include "common/types/stable_identity.h"
#include "gui_settings_states.h"
#include "settings_vocabulary.h"
#include "controller/contracts/workflow/source_selection.h"
#include "controller/contracts/workflow/view_state.h"
#include "controller/contracts/workflow/workflow_path_dialogs.h"
#include "controller/contracts/workflow/workflows.h"
#include "frameworks/reflection/reflected_field_policy.h"
#include "frameworks/reflection/reflection_metadata.h"

namespace mmltk::controller::contracts {
/// Derive a repeatable nonzero identifier from the full settings path.
[[nodiscard]] constexpr std::uint64_t settings_field_stable_id(std::string_view path) noexcept {
  return common::types::nonzero(common::types::from_text(path));
}

/// Metadata exposed for a single projected setting or optional presence control.
struct SettingsLeafFact {
  /// Zero-based position in reflected leaf traversal order.
  std::size_t ordinal{};
  /// Static path from the settings root to this control.
  std::string_view path{};
  /// Identity derived from the path independently of traversal position.
  std::uint64_t stable_id = 0U;
  /// Native declaration identity used to verify typed accessor matches.
  mmltk::frameworks::reflection::ReflectedMemberIdentity identity{};
  /// Feature scope inherited from the nearest applicable declaration.
  mmltk::controller::contracts::reflection::ReflectedWorkflowPolicy workflows{};
  /// Value restrictions declared by the field owner.
  mmltk::frameworks::reflection::FieldConstraint constraint{};
  /// Preferred control style when presenting the setting.
  mmltk::frameworks::reflection::PresentationKind presentation =
      mmltk::frameworks::reflection::PresentationKind::Default;
  /// Reflected provider name for catalog-backed choices, empty otherwise.
  std::string_view catalog_provider{};
  /// Optional picker metadata for a path or text setting.
  std::optional<WorkflowPathDialog> file_dialog{};
  /// Sibling source selector path for calibration data, empty for other fields.
  std::string_view calibration_source_path{};
  /// Whether clients can edit this leaf through settings commands.
  bool mutable_leaf = false;
  /// Whether the field or an ancestor participates in execution edits.
  bool execution_input = false;
};

/// Leaf metadata retaining the compile-time context for typed visitors.
template <class Context>
struct SettingsLeafAt final : SettingsLeafFact {
  /// Context exposing the declaration, ancestry and accessor for this leaf.
  using field = Context;
};

/// Identity accompanying a projected default value.
struct SettingsDefaultFact final {
  /// Static settings path whose default is being visited.
  std::string_view path{};
  /// Nonzero path identity shared with the corresponding leaf.
  std::uint64_t stable_id = 0U;
};

/// Invoke the visitor with each catalog provider type attached to the declaration.
template <class Declaration, class Visitor>
constexpr void visit_declaration_catalog_providers(Visitor& visitor) {
  Declaration::VisitAnnotations([&]<class Annotation>(const Annotation&) {
    /// Unqualified annotation inspected for catalog ownership.
    using A = std::remove_cvref_t<Annotation>;
    if constexpr (mmltk::frameworks::reflection::is_catalog_provider_annotation<A>)
      visitor.template operator()<typename A::provider_type>();
  });
}

/// Compile-time policy extraction and relation checks for settings publication.
namespace settings_projection_detail {
/// Fallback scope applied when no ancestor restricts a leaf to specific features.
inline constexpr contracts::reflection::ReflectedWorkflowPolicy all_feature_workflows{
  .workflows = contracts::reflection::all_feature_scope().values,
  .count = contracts::kFeatureCount,
};

/// Collect scope, catalog and picker annotations, rejecting duplicate or invalid metadata during
/// compilation.
template <class Declaration>
[[nodiscard]] consteval auto declaration_metadata() {
  /// Metadata declared directly on one field before inheritance.
  struct Result final {
    /// Optional explicit feature scope replacing an inherited one.
    std::optional<mmltk::controller::contracts::reflection::ReflectedWorkflowPolicy> workflows;
    /// Declared picker configuration when the member carries a dialog annotation.
    std::optional<WorkflowPathDialog> file_dialog;
    /// Static name of the validated catalog provider, if present.
    std::string_view catalog_provider;
  };

  Result result{};
  std::size_t dialog_count = 0U;
  std::size_t provider_count = 0U;
  Declaration::VisitAnnotations([&]<class Annotation>(const Annotation& annotation) {
    /// Normalized annotation type used to select the metadata policy.
    using A = std::remove_cvref_t<Annotation>;
    contracts::reflection::collect_workflow_scope(result.workflows, annotation);
    if constexpr (mmltk::controller::contracts::reflection::is_file_dialog_annotation<A>) {
      ++dialog_count;
      result.file_dialog = WorkflowPathDialog{
        .title = A::title,
        .filter = A::filter,
        .pattern = A::pattern,
        .mode = annotation.mode,
      };
    } else if constexpr (mmltk::frameworks::reflection::is_catalog_provider_annotation<A>) {
      ++provider_count;
      /// Catalog type required to expose a canonical identifier and valid rows.
      using Provider = typename A::provider_type;
      static_assert(Provider::valid(), "reflected catalog provider is invalid");
      static_assert(std::meta::has_identifier(^^Provider),
                    "catalog providers require canonical declaration identifiers");
      result.catalog_provider = mmltk::frameworks::reflection::type_name<Provider>();
    }
  });
  if (dialog_count > 1U)
    throw "settings declaration has duplicate file dialogs";
  if (provider_count > 1U)
    throw "settings declaration has duplicate catalog providers";
  if (result.workflows && !result.workflows->valid())
    throw "settings declaration has invalid feature scope";
  if (result.file_dialog &&
      (result.file_dialog->title.empty() || result.file_dialog->filter.empty() ||
       result.file_dialog->pattern.empty() ||
       !mmltk::frameworks::reflection::enum_contains(result.file_dialog->mode)))
    throw "settings declaration has invalid file-dialog metadata";
  return result;
}

/// Resolve the closest declared feature scope and accumulate execution flags along the field path.
template <class Field>
[[nodiscard]] consteval auto leaf_scope() {
  auto workflows = all_feature_workflows;
  bool execution = false;
  const auto inherit = [&]<class Declaration>() {
    constexpr auto metadata = declaration_metadata<Declaration>();
    workflows = metadata.workflows.value_or(workflows);
    execution |= execution_edit_member<Declaration::pointer>();
  };
  Field::VisitAncestors(inherit);
  inherit.template operator()<typename Field::declaration>();
  return std::pair{workflows, execution};
}
}  // namespace settings_projection_detail

/// Visit each leaf with its owner, declaration, type and complete UI metadata in reflected order.
template <class Root, class Visitor>
constexpr void visit_settings_leaves(Visitor&& visitor) {
  std::size_t ordinal = 0;
  settings_vocabulary::visit_fields<Root>([&]<class Field>(const auto& policy) {
    /// Member declaration supplying this field's local annotations.
    using Declaration = typename Field::declaration;
    /// Native member type used to reject dialogs on non-path fields.
    using Storage = typename Field::storage_type;
    constexpr auto metadata = settings_projection_detail::declaration_metadata<Declaration>();
    static_assert(
        !metadata.file_dialog || (Field::leaf && (std::same_as<Storage, std::string> ||
                                                  std::same_as<Storage, std::filesystem::path>)),
        "file dialog requires a path-like settings leaf");
    if constexpr (Field::leaf) {
      constexpr auto workflow_dialog = workflow_path_dialog<Field::accessor>();
      constexpr auto scope = settings_projection_detail::leaf_scope<Field>();
      constexpr auto source_path = [] consteval -> std::string_view {
        if constexpr (CalibrationDataPath<Field::accessor>) {
          constexpr auto source =
              Field::template sibling<&backend::models::rfdetr::DeploymentCalibration::source>;
          return std::define_static_string(
              frameworks::reflection::reflected_member_path<Root, source>().view());
        }
        return {};
      }();
      visitor.template operator()<typename Field::owner_type, Declaration,
                                  typename Field::value_type>(SettingsLeafAt<Field>{{
        .ordinal = ordinal++,
        .path = Field::path,
        .stable_id = settings_field_stable_id(Field::path),
        .identity = frameworks::reflection::accessor_member_identity<Root, Field::accessor>(),
        .workflows = scope.first,
        .constraint = policy.constraint,
        .presentation = policy.presentation,
        .catalog_provider = metadata.catalog_provider,
        .file_dialog = workflow_dialog ? workflow_dialog : metadata.file_dialog,
        .calibration_source_path = source_path,
        .mutable_leaf = Field::editable,
        .execution_input = scope.second,
      }});
    }
  });
}

/// Visit defaults by leaf identity, borrowing values for the call and reporting optional record
/// presence as a Boolean.
template <class Root, class Visitor>
void visit_settings_defaults(const Root& defaults, Visitor&& visitor) {
  settings_vocabulary::visit_fields<Root>(
      [&]<class Field>(const auto&, const auto& member) {
        if constexpr (Field::leaf) {
          const SettingsDefaultFact identity{Field::path, settings_field_stable_id(Field::path)};
          if constexpr (Field::kind == settings_vocabulary::FieldKind::Presence)
            visitor
                .template operator()<typename Field::owner_type, typename Field::declaration, bool>(
                    identity, member.has_value());
          else
            visitor.template operator()<typename Field::owner_type, typename Field::declaration,
                                        typename Field::value_type>(identity, member);
        }
      },
      defaults);
}
/// Require a unique editable path with the expected destination type and member identity.
template <class Root, auto Destination>
inline constexpr bool kUniqueMutableSettingsLeaf = [] consteval {
  /// Resolve the typed destination against the reflected settings index.
  using namespace frameworks::reflection;
  constexpr auto path = reflected_member_path<Root, Destination>();
  constexpr auto ordinal = settings_vocabulary::kPathIndex<Root>.find(path.view());
  if constexpr (!ordinal || !settings_vocabulary::kPathIndex<Root>.unique())
    return false;
  else {
    /// Indexed leaf checked against the original destination accessor.
    using Field = settings_vocabulary::LeafAt<Root, *ordinal>;
    return Field::editable &&
           std::same_as<typename Field::value_type, accessor_value_t<Root, Destination>> &&
           accessor_member_identity<Root, Field::accessor>() ==
               accessor_member_identity<Root, Destination>();
  }
}();

/// Visit each annotated prediction source with its verified mutable settings path.
template <class Visitor>
constexpr void visit_prediction_source_settings(Visitor&& visitor) {
  visit_prediction_source_fields([&]<SourceKind Kind, auto Member>() {
    constexpr auto path =
        mmltk::frameworks::reflection::member_path<&GuiSettingsState::workflows,
                                                   &WorkflowSettingsState::predict,
                                                   &PredictViewState::source, Member>;
    static_assert(kUniqueMutableSettingsLeaf<GuiSettingsState, path>);
    visitor.template operator()<Kind, path>();
  });
}

/// Bind a catalog relation to the settings subtree containing its selector.
template <class Root, class Relation, auto Selector>
struct SettingsRelation final {
  /// Translate a destination-relative member path to the enclosing settings root.
  template <auto Relative>
  static constexpr auto rebase =
      frameworks::reflection::rebase_member_path<Root, typename Relation::destination_type>(
          Selector, Relative);
  /// Root-relative accessor for the relation's private override storage.
  static constexpr auto overrides = rebase<Relation::destination_override_state>;

  /// Visit each relation entry with its destination rebased onto settings.
  template <class Visitor>
  static constexpr void visit_destinations(Visitor&& visitor) {
    Relation::VisitMembers(
        [&]<class Entry>() { visitor.template operator()<Entry, rebase<Entry::destination>>(); });
  }

  /// Check selector identity, override storage shape and unique editable destinations at compile
  /// time.
  static constexpr bool valid = [] consteval {
    /// Inspect reflected storage and accessor identities during relation validation.
    using namespace frameworks::reflection;
    /// Actual override value type reached from the enclosing settings object.
    using Override = accessor_value_t<Root, overrides>;
    /// Unsigned mask type representing allowed relation override bits.
    using Bits = std::remove_cvref_t<decltype(Relation::valid_bits)>;
    if constexpr (!std::same_as<Override, typename Relation::override_state_type> ||
                  !std::unsigned_integral<Bits> ||
                  !std::same_as<accessor_value_t<Root, Selector>,
                                accessor_value_t<typename Relation::destination_type,
                                                 Relation::destination_selector>>)
      return false;
    else {
      if (!Relation::audit() ||
          !opaque_relation_storage_shape_is_valid<Override>(
              static_cast<std::uint64_t>(Relation::valid_bits)) ||
          !kUniqueMutableSettingsLeaf<Root, Selector> ||
          accessor_member_identity<Root, Selector>() !=
              accessor_member_identity<Root, rebase<Relation::destination_selector>>())
        return false;
      std::vector<ReflectedMemberIdentity> destinations;
      bool unique = true;
      visit_destinations([&]<class Entry, auto Destination>() {
        constexpr auto identity = accessor_member_identity<Root, Destination>();
        for (const auto& prior : destinations)
          unique = unique && prior != identity;
        destinations.push_back(identity);
        unique = unique && kUniqueMutableSettingsLeaf<Root, Destination>;
      });
      return unique;
    }
  }();
};

namespace settings_projection_detail {
/// Report catalog relations and opaque storage members to separate visitors in one traversal.
template <class Root, class RelationVisitor, class OpaqueVisitor>
constexpr void visit_claims(RelationVisitor&& relation, OpaqueVisitor&& opaque) {
  settings_vocabulary::visit_fields<Root>([&]<class Field>(const auto&) {
    if constexpr (Field::kind == settings_vocabulary::FieldKind::Opaque)
      opaque.template operator()<Field::accessor>();
    auto provider = [&]<class Provider>() {
      if constexpr (frameworks::reflection::HasCatalogProviderRelation<Provider>)
        relation.template
        operator()<Provider, frameworks::reflection::catalog_provider_relation<Provider>,
                   Field::accessor>();
    };
    visit_declaration_catalog_providers<typename Field::declaration>(provider);
  });
}
}  // namespace settings_projection_detail

/// Require valid catalog relations and exactly one owner for every opaque settings field.
template <class Root>
[[nodiscard]] consteval bool settings_relations_are_valid() {
  /// Compare reflected identities of claimed and declared opaque storage.
  using namespace frameworks::reflection;
  std::vector<ReflectedMemberIdentity> opaque, claims;
  bool valid = true;
  settings_projection_detail::visit_claims<Root>(
      [&]<class Provider, class Relation, auto Selector>() {
        if constexpr (requires {
                        { Relation::audit() } -> std::same_as<bool>;
                        Relation::source_selector;
                        Relation::destination_selector;
                        Relation::destination_override_state;
                        Relation::valid_bits;
                      }) {
          /// Settings-bound relation used to verify each provider's storage claim.
          using Projection = SettingsRelation<Root, Relation, Selector>;
          valid &= Projection::valid;
          claims.push_back(accessor_member_identity<Root, Projection::overrides>());
        } else
          valid = false;
      },
      [&]<auto Accessor>() { opaque.push_back(accessor_member_identity<Root, Accessor>()); });
  if (!valid || opaque.size() != claims.size())
    return false;
  for (const auto& storage : opaque) {
    std::size_t count = 0;
    for (const auto& claim : claims)
      count += claim == storage;
    if (count != 1U)
      return false;
  }
  return true;
}

/// Visit provider, relation and selector only after compile-time ownership checks pass.
template <class Root, class Visitor>
constexpr void visit_settings_relations(Visitor&& visitor) {
  static_assert(settings_relations_are_valid<Root>(),
                "settings relations must resolve uniquely to mutable canonical leaves and claim "
                "opaque storage once");
  settings_projection_detail::visit_claims<Root>(visitor, []<auto>() {});
}
}  // namespace mmltk::controller::contracts
