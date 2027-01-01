#pragma once
#include <concepts>
#include <cstdint>
#include <initializer_list>
#include <iomanip>
#include <ostream>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include "mmltk/frameworks/reflection/member_path.h"
#include "mmltk/frameworks/reflection/member_relation.h"
#include "binding_writer.h"
#include "controller/browser/schema/application_schema.h"
#include "settings_access_emitter.h"
#include "value_emitter.h"
#include "controller/contracts/settings/settings_projection.h"
#include "frameworks/reflection/reflected_field_policy.h"
#include "frameworks/reflection/reflection_metadata.h"

namespace mmltk::controller::browser::binding {
/// Generate Rust catalog rows, settings relations and edit operations from the schema's providers.
template <class Schema>
class ApplicationCatalogEmitter final {
  /// Settings root against which provider destinations are resolved.
  using Settings = typename Schema::settings_type;
  /// Borrow the shared definition registry for the full catalog pass.
  ApplicationBindingWriter& writer;
  /// Destination stream borrowed from the same registry owner.
  std::ostream& output_;

  /// Return the reflected destination path, Rust variant and operation suffix for a relation
  /// member.
  template <class Relation, class Entry>
  static auto RelationFieldNames(const std::string& prefix) {
    constexpr auto path =
        reflect::reflected_member_path<typename Relation::destination_type, Entry::destination>();
    constexpr auto terminal = std::remove_cvref_t<decltype(Entry::destination)>::terminal_member;
    return std::tuple{path, rust_identifier(reflect::materialized_member_name<terminal>(), true),
                      prefix + "_" + rust_identifier(path.view(), false)};
  }

  /// Generate value-level override, selection and reset behavior once per destination type across
  /// settings paths.
  template <class Provider, class Relation>
  void EmitRelationValueOperations() {
    const std::string source = native_source<Provider>() + " value relation";
    const std::string provider_name = rust_identifier(reflect::type_name<Provider>(), true);
    const std::string field_type = provider_name + "RelationField";
    const std::string value_type = rust_type<typename Relation::destination_type>();
    const std::string value_prefix =
        rust_relation_identifier(reflect::type_name<typename Relation::destination_type>());
    const std::string override_type = rust_type<typename Relation::override_state_type>();
    const std::string rows_name = rust_constant_identifier(reflect::type_name<Provider>());
    // One implementation per value type, independent of every settings-root path.
    if (!writer.reserve("module", "select_" + value_prefix, source))
      return;
    writer.define("module", field_type, source);
    writer.define("impl " + field_type, "bit", source);
    for (const auto method : {"overridden", "set_override", "clear_override"})
      writer.define("impl " + override_type, method, source);
    constexpr auto selector = reflect::reflected_member_path<typename Relation::destination_type,
                                                             Relation::destination_selector>();
    constexpr auto source_selector =
        reflect::reflected_member_path<typename Relation::source_type, Relation::source_selector>();
    constexpr auto overrides =
        reflect::reflected_member_path<typename Relation::destination_type,
                                       Relation::destination_override_state>();
    const auto visit_fields = [&]<class Visitor>(Visitor&& visitor) {
      Relation::VisitMembers([&]<class Entry>() {
        const auto [path, variant, suffix] = RelationFieldNames<Relation, Entry>(value_prefix);
        visitor.template operator()<Entry>(path, variant, suffix);
      });
    };
    output_ << "#[derive(Debug, Clone, Copy, PartialEq, Eq)]\npub enum " << field_type << " {\n";
    ApplicationBindingSection bits, selection, reset, edits, clears;
    const auto bit_type = rust_type<decltype(Relation::valid_bits)>();
    visit_fields([&]<class Entry>(const auto& path, const auto& variant, const auto&) {
      writer.define("enum " + field_type, variant, source + " " + std::string(path.view()));
      output_ << variant << ",\n";
      bits << "Self::" << variant << " => ";
      emit_catalog_value(bits, Relation::template bit<Entry::destination>());
      bits << bit_type << ",\n";
    });
    output_ << "}\nimpl " << field_type << " { fn bit(self) -> " << bit_type << " { match self {\n"
            << bits.view();
    output_ << "} } }\nimpl " << override_type << " {\n"
            << "pub fn overridden(&self, field: " << field_type
            << ") -> bool { self.0 & field.bit() != 0 }\n"
            << "fn set_override(&mut self, field: " << field_type
            << ") { self.0 |= field.bit(); }\n"
            << "fn clear_override(&mut self, field: " << field_type
            << ") { self.0 &= !field.bit(); }\n}\n";
    const auto state_key = rust_field_path(selector.view());
    const auto row_key = rust_field_path(source_selector.view());
    const auto flags = rust_field_path(overrides.view());
    visit_fields([&]<class Entry>(const auto& path, const auto& variant, const auto& suffix) {
      /// Destination member type returned or updated by an individual relation operation.
      using Field =
          reflect::accessor_value_t<typename Relation::destination_type, Entry::destination>;
      constexpr auto source_path =
          reflect::reflected_member_path<typename Relation::source_type, Entry::source>();
      for (const auto operation : {"effective_", "edit_", "reset_"})
        writer.define("module", operation + suffix, source + " " + std::string(path.view()));
      const auto field = rust_field_path(path.view());
      const auto type = rust_type<Field>();
      output_ << "pub fn effective_" << suffix << "(state: &" << value_type << ") -> " << type
              << " { if state" << flags << ".overridden(" << field_type << "::" << variant
              << ") { state" << field << ".clone() } else { " << rows_name
              << ".iter().find(|row| row" << row_key << " == state" << state_key << ").unwrap_or(&"
              << rows_name << "[0])" << rust_field_path(source_path.view()) << ".clone() } }\n"
              << "pub fn edit_" << suffix << "(state: &mut " << value_type << ", value: " << type
              << ") { state" << field << " = value; state" << flags << ".set_override("
              << field_type << "::" << variant << "); }\n"
              << "pub fn reset_" << suffix << "(state: &mut " << value_type << ") { state" << flags
              << ".clear_override(" << field_type << "::" << variant << "); let value = effective_"
              << suffix << "(state); state" << field << " = value; }\n";
      selection << "state" << field << " = effective_" << suffix << "(state);\n";
      reset << "reset_" << suffix << "(state);\n";
      edits << "Self::" << variant << "(value) => edit_" << suffix << "(state, value),\n";
      clears << field_type << "::" << variant << " => reset_" << suffix << "(state),\n";
    });
    writer.define("module", "reset_" + value_prefix, source);
    /// Type accepted when choosing a different catalog entry.
    using SelectorValue = reflect::accessor_value_t<typename Relation::destination_type,
                                                    Relation::destination_selector>;
    output_ << "pub fn select_" << value_prefix << "(state: &mut " << value_type
            << ", value: " << rust_type<SelectorValue>() << ") { state" << state_key
            << " = value;\n"
            << selection.view() << "}\npub fn reset_" << value_prefix << "(state: &mut "
            << value_type << ") {\n"
            << reset.view() << "}\n";
    const std::string edit_type = value_type + "Edit";
    constexpr auto selector_member =
        std::remove_cvref_t<decltype(Relation::destination_selector)>::terminal_member;
    const auto selector_variant =
        rust_identifier(reflect::materialized_member_name<selector_member>(), true);
    writer.define("module", edit_type, source);
    for (const auto& variant : {selector_variant, std::string("Clear"), std::string("Reset")})
      writer.define("enum " + edit_type, variant, source);
    writer.define("impl " + edit_type, "apply", source);
    output_ << "#[derive(Debug, Clone, PartialEq)]\npub enum " << edit_type << " {\n"
            << selector_variant << "(" << rust_type<SelectorValue>() << "),\n";
    visit_fields([&]<class Entry>(const auto& path, const auto& variant, const auto&) {
      /// Payload type for a concrete edit variant targeting this member.
      using Field =
          reflect::accessor_value_t<typename Relation::destination_type, Entry::destination>;
      writer.define("enum " + edit_type, variant, source + " " + std::string(path.view()));
      output_ << variant << "(" << rust_type<Field>() << "),\n";
    });
    output_ << "Clear(" << field_type << "), Reset,\n}\nimpl " << edit_type
            << " { pub fn apply(self, state: &mut " << value_type << ") { match self {\n"
            << "Self::" << selector_variant << "(value) => select_" << value_prefix
            << "(state, value),\n";
    output_ << edits.view() << "Self::Clear(field) => match field {\n" << clears.view();
    output_ << "}, Self::Reset => reset_" << value_prefix << "(state),\n} } }\n";
  }

public:
  /// Retain the writer and its output stream for related catalog sections.
  explicit ApplicationCatalogEmitter(ApplicationBindingWriter& target)
      : writer(target), output_(target.output()) {}

  /// Emit relation metadata and settings-root edits. Return the grouped stable field identities for
  /// downstream emission.
  std::set<std::uint64_t> EmitSettingsRelations() {
    std::set<std::uint64_t> grouped;
    const auto visit_destinations = []<class Relation, auto Selector>(auto&& visitor) {
      contracts::SettingsRelation<Settings, Relation, Selector>::visit_destinations(
          [&]<class Entry, auto destination>() {
            constexpr auto path = reflect::reflected_member_path<Settings, destination>();
            visitor.template operator()<Entry>(path.view());
          });
    };
    output_ << "#[derive(Debug, Clone, Copy, PartialEq, Eq)]\n";
    emit_metadata_struct(writer, "SettingsRelationFact", "canonical typed settings relations",
                         {{"stable_field_id", "u64"},
                          {"source_path", "&'static str"},
                          {"destination_path", "&'static str"}});
    Schema::VisitCatalogProviders([&]<class Provider, class Row>(const auto&) {
      if constexpr (reflect::HasCatalogProviderRelation<Provider>) {
        /// Provider mapping from catalog row values to editable settings destinations.
        using Relation = reflect::catalog_provider_relation<Provider>;
        EmitRelationValueOperations<Provider, Relation>();
        const std::string facts_name =
            rust_constant_identifier(reflect::type_name<Provider>()) + "_RELATION";
        writer.define("module", facts_name, native_source<Provider>() + " settings relation facts");
        output_ << "pub static " << facts_name << ": &[SettingsRelationFact] = &[\n";
        contracts::visit_settings_relations<Settings>(
            [&]<class PathProvider, class PathRelation, auto Selector>() {
              if constexpr (std::same_as<Provider, PathProvider>) {
                visit_destinations.template operator()<PathRelation, Selector>(
                    [&]<class Entry>(std::string_view path) {
                      constexpr auto source =
                          reflect::reflected_member_path<typename Relation::source_type,
                                                         Entry::source>();
                      output_ << "SettingsRelationFact { stable_field_id: "
                              << contracts::settings_field_stable_id(path)
                              << ", source_path: " << std::quoted(source.view())
                              << ", destination_path: " << std::quoted(path) << " },\n";
                    });
              }
            });
        output_ << "];\n";
      }
    });
    contracts::visit_settings_relations<Settings>(
        [&]<class Provider, class Relation, auto Selector>() {
          constexpr auto selector = reflect::reflected_member_path<Settings, Selector>();
          grouped.insert(contracts::settings_field_stable_id(selector.view()));
          const auto separator = selector.view().rfind('.');
          const auto parent = separator == std::string_view::npos
                                  ? std::string_view{}
                                  : selector.view().substr(0U, separator);
          const std::string value_prefix =
              rust_relation_identifier(reflect::type_name<typename Relation::destination_type>());
          const std::string source =
              native_source<Provider>() + " settings relation " + std::string(parent);
          const std::string edit_type = rust_type<typename Relation::destination_type>() + "Edit";
          const std::string field_type =
              rust_identifier(reflect::type_name<Provider>(), true) + "RelationField";
          const auto access = rust_field_path(parent);
          const auto setting_type = rust_type<Settings>();
          ApplicationBindingSection resets, edits, clears;
          visit_destinations.template operator()<Relation, Selector>([&]<class Entry>(
                                                                         std::string_view path) {
            /// Destination type used to generate settings-specific updates and resets.
            using Field =
                reflect::accessor_value_t<typename Relation::destination_type, Entry::destination>;
            const auto [relative, variant, value_suffix] =
                RelationFieldNames<Relation, Entry>(value_prefix);
            const auto suffix = rust_identifier(path, false);
            grouped.insert(contracts::settings_field_stable_id(path));
            const auto field = settings_accessor(path);
            const auto origin = source + " " + std::string(relative.view());
            writer.function("edit_relation_" + suffix, origin)
                << "(state: &mut " << setting_type << ", value: " << rust_type<Field>()
                << ") -> SettingsChange { edit_" << value_suffix << "(&mut state" << access
                << ", value.clone()); " << field << ".change(value) }\n";
            writer.function("clear_relation_" + suffix, origin)
                << "(state: &mut " << setting_type << ") -> SettingsChange { reset_" << value_suffix
                << "(&mut state" << access << "); SettingsChange { field: " << field
                << ".leaf, value: Value::Null } }\n";
            resets << "clear_relation_" << suffix << "(state),\n";
            edits << edit_type << "::" << variant << "(value) => vec![edit_relation_" << suffix
                  << "(state, value)],\n";
            clears << field_type << "::" << variant << " => clear_relation_" << suffix
                   << "(state),\n";
          });
          const auto suffix = parent.empty() ? value_prefix : rust_identifier(parent, false);
          const auto reset = "reset_relation_" + suffix;
          writer.function(reset, source)
              << "(state: &mut " << setting_type << ") -> [SettingsChange; "
              << Relation::member_count << "] { [\n"
              << resets.view() << "] }\n";
          constexpr auto selector_member =
              std::remove_cvref_t<decltype(Relation::destination_selector)>::terminal_member;
          const auto selector_variant =
              rust_identifier(reflect::materialized_member_name<selector_member>(), true);
          writer.function("edit_relation_" + suffix, source)
              << "(state: &mut " << setting_type << ", edit: " << edit_type
              << ") -> Vec<SettingsChange> { match edit {\n"
              << edit_type << "::" << selector_variant << "(value) => { select_" << value_prefix
              << "(&mut state" << access;
          output_ << ", value.clone()); vec![" << settings_accessor(selector.view())
                  << ".change(value)] },\n";
          output_ << edits.view() << edit_type << "::Clear(field) => vec![match field {\n"
                  << clears.view() << "}], " << edit_type << "::Reset => " << reset
                  << "(state).into(),\n} }\n";
        });
    return grouped;
  }

  /// Publish typed catalog arrays, row metadata and dialog facts using the supplied dialog entries.
  void EmitCatalogs(std::string_view dialogs) {
    writer.define("module", "ApplicationCatalogRow", "canonical typed catalog rows");
    writer.define("module", "application_catalog_rows", "canonical typed catalog rows");
    writer.define("module", "decode_application_catalog_row", "canonical typed catalog rows");
    writer.define("module", "CATALOG_PROVIDERS", "canonical catalog providers");
    writer.define("module", "CATALOG_ROWS", "canonical catalog rows");
    writer.define("module", "FILE_DIALOGS", "canonical file-dialog projection");
    output_ << "\n#[derive(Debug, Clone, Copy, PartialEq, Eq)]\n";
    emit_metadata_struct(writer, "CatalogProviderFact", "canonical catalog providers",
                         {{"stable_id", "u64"},
                          {"identity", "&'static str"},
                          {"name", "&'static str"},
                          {"row_type", "&'static str"},
                          {"row_count", "usize"}});
    output_ << "#[derive(Debug, Clone, Copy, PartialEq, Eq)]\n";
    emit_metadata_struct(writer, "CatalogRowFact", "canonical catalog rows",
                         {{"provider_id", "u64"},
                          {"stable_id", "u64"},
                          {"key", "&'static str"},
                          {"index", "usize"}});
    ApplicationBindingSection variants, conversions, decoders, values, providers, rows;
    Schema::VisitCatalogProviders(
        [&]<class Provider, class Row>(const ApplicationCatalogProviderFact& provider) {
          const auto static_name = rust_constant_identifier(provider.name);
          const auto variant = rust_identifier(provider.name, true);
          const auto source = "catalog provider " + std::string(provider.name);
          const auto type = rust_type<Row>();
          writer.define("module", static_name, source);
          writer.define("enum ApplicationCatalogRow", variant, source);
          output_ << "pub static " << static_name << ": &[" << type << "] = &[\n";
          Schema::template VisitCatalogRows<Provider>(
              [&]<class ActualProvider, class ActualRow>(const auto& fact, const ActualRow& row) {
                emit_catalog_value(output_, row);
                output_ << ",\n";
                values << "CatalogValueFact { provider_id: " << fact.provider_id
                       << ", stable_id: " << fact.stable_id << ", key: " << std::quoted(fact.key)
                       << ", value: ApplicationCatalogRow::" << variant << "(" << static_name << "["
                       << fact.index << "].clone()) },\n";
                rows << "CatalogRowFact { provider_id: " << fact.provider_id
                     << ", stable_id: " << fact.stable_id << ", key: " << std::quoted(fact.key)
                     << ", index: " << fact.index << " },\n";
              });
          output_ << "];\n";
          variants << "    " << variant << "(" << type << "),\n";
          conversions << "Self::" << variant << "(value) => value.into_application_value(),\n";
          decoders << provider.stable_id << " => Ok(ApplicationCatalogRow::" << variant
                   << "(FromApplicationValue::from_application_value(value)?)),\n";
          providers << "CatalogProviderFact { stable_id: " << provider.stable_id
                    << ", identity: " << std::quoted(provider.identity)
                    << ", name: " << std::quoted(provider.name)
                    << ", row_type: " << std::quoted(provider.row_type)
                    << ", row_count: " << Provider::rows.size() << " },\n";
        });
    output_ << "#[derive(Debug, Clone, PartialEq)]\npub enum ApplicationCatalogRow {\n"
            << variants.view()
            << "}\nimpl IntoApplicationValue for ApplicationCatalogRow { fn "
               "into_application_value(self) -> Value { match self {\n"
            << conversions.view()
            << "} } }\npub fn decode_application_catalog_row(provider_id: u64, value: Value) -> "
               "Result<ApplicationCatalogRow, String> { match provider_id {\n"
            << decoders.view()
            << "_ => Err(\"unknown catalog provider\".into()), } }\n"
               "#[derive(Debug, Clone, PartialEq)]\n";
    emit_metadata_struct(writer, "CatalogValueFact", "canonical typed catalog rows",
                         {{"provider_id", "u64"},
                          {"stable_id", "u64"},
                          {"key", "&'static str"},
                          {"value", "ApplicationCatalogRow"}});
    output_ << "pub fn application_catalog_rows() -> Vec<CatalogValueFact> { vec![\n"
            << values.view() << "] }\npub static CATALOG_PROVIDERS: &[CatalogProviderFact] = &[\n"
            << providers.view() << "];\npub static CATALOG_ROWS: &[CatalogRowFact] = &[\n"
            << rows.view();
    output_ << "];\n#[derive(Debug, Clone, Copy, PartialEq, Eq)]\n";
    emit_metadata_struct(writer, "FileDialogFact", "canonical file-dialog projection",
                         {{"stable_field_id", "u64"},
                          {"title", "&'static str"},
                          {"filter", "&'static str"},
                          {"pattern", "&'static str"},
                          {"field_path", "&'static str"},
                          {"workflows", "&'static [FeatureId]"},
                          {"mode", "FileDialogMode"}});
    output_ << "pub static FILE_DIALOGS: &[FileDialogFact] = &[\n" << dialogs << "];\n";
  }
};
}  // namespace mmltk::controller::browser::binding
