#pragma once
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <iomanip>
#include <limits>
#include <ostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include "binding_writer.h"
#include "value_emitter.h"
#include "controller/browser/schema/value_schema.h"
#include "controller/contracts/workflow/workflows.h"
#include "frameworks/reflection/field_policy.h"
#include "frameworks/reflection/record_projection.h"
#include "frameworks/reflection/reflected_field_policy.h"
#include "frameworks/reflection/reflection_metadata.h"
#include "frameworks/serialization/cbor_wire.h"
#include "frameworks/serialization/reflected_cbor.h"

namespace mmltk::controller::browser::binding {
/// Discover reachable application types and emit Rust declarations, codecs and reflection facts.
template <class PageColumns>
class ApplicationTypeEmitter final {
  /// Shared registry coordinating type definitions and their methods.
  ApplicationBindingWriter& writer;
  /// Borrowed destination for type declarations and implementations.
  std::ostream& output_;
  /// Accumulated metadata for reachable types and their workflow scope.
  ApplicationBindingSection type_facts_;
  /// Accumulated owner, field and annotation facts for reflected records.
  ApplicationBindingSection field_facts_;

public:
  /// Bind a generation pass to the writer and its destination.
  explicit ApplicationTypeEmitter(ApplicationBindingWriter& target)
      : writer(target), output_(target.output()) {}

  /// Traverse a pack of root types in the supplied order.
  template <class... Types>
  void EmitTypes() {
    (EmitType<Types>(), ...);
  }

  /// Recursively project container elements and emit unique enum, variant and record definitions
  /// with their conversions.
  template <class Value>
  void EmitType() {
    /// Native type after removing references and outer qualifiers for schema matching.
    using Type = std::remove_cvref_t<Value>;
    if constexpr (schema::Optional<Type>::value) {
      EmitType<typename schema::Optional<Type>::value_type>();
    } else if constexpr (schema::ByteSequence<Type>::value) {
      return;
    } else if constexpr (schema::Sequence<Type>::value) {
      EmitType<typename schema::Sequence<Type>::value_type>();
    } else if constexpr (std::is_enum_v<Type>) {
      const auto name = rust_type<Type>();
      if (!emit_enum_declaration<Type>(writer, name))
        return;
      output_ << "impl IntoApplicationValue for " << name
              << " { fn into_application_value(self) -> Value { Value::Text(match self {\n";
      ApplicationBindingSection decode, values;
      for (const auto entry : reflect::enum_entries<Type>()) {
        const auto variant = rust_identifier(entry.name, true);
        output_ << "    Self::" << variant << " => \"" << entry.name << "\",\n";
        decode << "    Value::Text(value) if value == \"" << entry.name
               << "\" => Ok(Self::" << variant << "),\n";
        values << "    " << name << "::" << variant << ",\n";
      }
      output_
          << "}.into()) } }\nimpl FromApplicationValue for " << name
          << " { fn from_application_value(value: Value) -> Result<Self, String> { match value {\n"
          << decode.view() << "    _ => Err(\"invalid enum symbol\".into()), } } }\n\n";
      const auto inventory = rust_constant_identifier(name) + "_VALUES";
      writer.define("module", inventory, native_source<Type>() + " enum inventory");
      output_ << "pub const " << inventory << ": &[" << name << "] = &[\n"
              << values.view() << "];\n\n";
    } else if constexpr (NamedVariant<Type>) {
      EmitVariant<Type, typename Type::variant_type>(true);
    } else if constexpr (schema::Variant<Type>::value) {
      EmitVariant<Type, Type>(false);
    } else if constexpr (schema::ReflectedObject<Type> && !std::same_as<Type, std::string> &&
                         !std::same_as<Type, std::filesystem::path>) {
      static_assert(schema::valid_fixed_text_shape<Type>(),
                    "fixed-text boundary declaration is invalid");
      const auto name = rust_type<Type>();
      if (!writer.reserve_type<Type>(name))
        return;
      visit_rust_fields<Type>(
          [&]<class Field, class>(const auto&, const std::string&) { EmitType<Field>(); });
      if constexpr (reflect::kOpaqueRelationStorage<Type>) {
        std::string_view member_name;
        std::string storage_type;
        std::uint64_t maximum = 0U;
        visit_rust_fields<Type>([&]<class Field, class>(const auto& fact, const std::string&) {
          static_assert(std::unsigned_integral<Field>,
                        "opaque relation storage must use an unsigned integral field");
          member_name = fact.member_name;
          storage_type = rust_type<Field>();
          if (!fact.constraint.has_maximum ||
              fact.constraint.maximum <
                  static_cast<long double>(std::numeric_limits<Field>::min()) ||
              fact.constraint.maximum > static_cast<long double>(std::numeric_limits<Field>::max()))
            throw std::logic_error("opaque relation storage requires an integral maximum");
          maximum = static_cast<std::uint64_t>(fact.constraint.maximum);
        });
        if constexpr (reflect::record_field_count<Type>() != 1U)
          throw std::logic_error("opaque relation storage must contain exactly one field");
        output_ << "#[derive(Debug, Clone, PartialEq)]\npub struct " << name << "(" << storage_type
                << ");\nimpl IntoApplicationValue for " << name
                << " { fn into_application_value(self) -> Value { Value::Object(vec!["
                   "(\""
                << member_name
                << "\".into(), self.0.into_application_value())]) } }\n"
                   "impl FromApplicationValue for "
                << name
                << " { fn from_application_value(value: Value) -> Result<Self, String> { "
                   "let mut fields = object(value)?; let storage: "
                << storage_type
                << " = FromApplicationValue::from_application_value(take_field(&mut fields, \""
                << member_name << "\")?)?; if storage > " << maximum
                << " { return Err(\"field above maximum\".into()) } "
                   "if !fields.is_empty() { return Err(\"unknown object field\".into()) } "
                   "Ok(Self(storage)) } }\n\n";
        CollectMetadata<Type>(name);
        return;
      }
      output_ << "#[derive(Debug, Clone, PartialEq)]\npub struct " << name << " {\n";
      visit_rust_fields<Type>([&]<class Field, class>(const auto& fact, const std::string& member) {
        writer.define("struct " + name, member,
                      native_source<Type>() + "." + std::string(fact.member_name));
        output_ << "    pub " << member << ": " << rust_type<Field>() << ",\n";
      });
      output_ << "}\n";
      if constexpr (std::same_as<Type, PageColumns>) {
        writer.define("impl " + name, "append_page",
                      native_source<Type>() + " paged catalog columns");
        output_ << "impl " << name << " { pub fn append_page(&mut self, page: Self) {\n";
        visit_rust_fields<Type>([&]<class Field, class>(const auto&, const std::string& member) {
          static_assert(schema::Sequence<Field>::value, "paged schema columns must be sequences");
          output_ << "self." << member << ".extend(page." << member << ");\n";
        });
        output_ << "} }\n";
      }
      if constexpr (reflect::fixed_text_annotation_count<Type>() == 1U) {
        constexpr auto policy = reflect::fixed_text_policy_of<Type>();
        output_
            << "impl TryFrom<&str> for " << name
            << " { type Error = String; fn try_from(value: &str) -> Result<Self, Self::Error> {\n"
            << "if value.is_empty() { return Err(\"fixed text must not be empty\".into()) }\n"
            << "if value.len() > " << policy.capacity
            << " { return Err(\"fixed text capacity exceeded\".into()) }\n";
        if constexpr (policy.characters == reflect::FixedTextCharacterPolicy::PrintableAscii)
          output_ << "if !value.bytes().all(|byte| (0x20..0x7f).contains(&byte)) "
                     "{ return Err(\"fixed text contains a non-printable character\".into()) }\n";
        output_ << "let mut bytes = [0_u8; " << policy.capacity
                << "]; bytes[..value.len()].copy_from_slice(value.as_bytes());\n"
                   "let size = value.len().try_into().map_err(|_| \"fixed text size "
                   "overflow\".to_owned())?;\n"
                   "Ok(Self { bytes: crate::application_codec::ByteArray(bytes), size }) } }\n";
      }
      EmitCodec(
          name,
          [&](bool transport, const char* method) {
            output_ << "Value::" << (transport ? "Array" : "Object") << "(vec![\n";
            visit_rust_fields<Type>([&]<class, class>(const auto& fact, const std::string& member) {
              if (!transport)
                output_ << "(\"" << fact.member_name << "\".into(), ";
              output_ << "self." << member << '.' << method << "()" << (transport ? "" : ")")
                      << ",\n";
            });
            output_ << "])";
          },
          [&](bool transport, const char* method) {
            if (transport)
              output_ << "let mut fields = crate::application_codec::transport_fields(value, "
                      << reflect::record_field_count<Type>() << ")?;\n";
            else
              emit_named_field_split<Type>(output_);
            std::size_t slot = 0;
            visit_rust_fields<Type>(
                [&]<class Field, class>(const auto& fact, const std::string& member) {
                  output_ << "let " << member << ": " << rust_type<Field>()
                          << " = FromApplicationValue::" << method << "(";
                  if (transport)
                    output_ << "fields.next().ok_or(\"missing positional field\")?";
                  else {
                    output_ << "__slot" << slot++;
                    if constexpr (schema::Optional<Field>::value)
                      output_ << ".unwrap_or(Value::Null)";
                    else
                      output_ << ".ok_or(\"missing field " << fact.member_name << "\")?";
                  }
                  output_ << ").map_err(|error| format!(\"" << name << "." << fact.member_name
                          << ": {error}\"))?;\n";
                  emit_constraint<Field>(output_, member, fact.constraint);
                });
            if (!transport)
              output_ << "if __unknown.is_some() { return Err(\"unknown object field\".into()) }\n";
            if constexpr (reflect::fixed_text_annotation_count<Type>() == 1U) {
              constexpr auto policy = reflect::fixed_text_policy_of<Type>();
              output_ << "let fixed_size: usize = size.try_into().map_err(|_| \"fixed text size "
                         "overflow\")?;\n"
                         "if fixed_size == 0 || fixed_size > "
                      << policy.capacity
                      << " { return Err(format!(\"invalid fixed text size: " << name
                      << ".size={fixed_size}, expected 1..=" << policy.capacity
                      << "\")) }\n"
                         "if bytes.0[fixed_size..].iter().any(|byte| *byte != 0) "
                         "{ return Err(\"fixed text tail is not canonical\".into()) }\n";
              if constexpr (policy.characters == reflect::FixedTextCharacterPolicy::PrintableAscii)
                output_
                    << "if bytes.0[..fixed_size].iter().any(|byte| !(0x20..0x7f).contains(byte)) "
                       "{ return Err(\"invalid fixed text character\".into()) }\n";
            }
            output_ << "Ok(Self {\n";
            visit_rust_fields<Type>([&]<class, class>(const auto&, const std::string& member) {
              output_ << "    " << member << ",\n";
            });
            output_ << "})";
          });
      CollectMetadata<Type>(name);
    } else if constexpr (!builtin_value<Type>) {
      throw std::logic_error("unsupported reachable application boundary type at `" +
                             native_source<Type>() + "`");
    }
  }

  /// Emit one visitor per snapshot type that reports the Rust names of unequal fields.
  template <class Type>
  void EmitSnapshotFieldComparison() {
    const auto name = rust_type<Type>();
    if (!writer.reserve("impl " + name, "visit_differing_fields",
                        native_source<Type>() + " snapshot field comparison"))
      return;
    output_ << "impl " << name
            << " {\n    pub fn visit_differing_fields(&self, other: &Self, mut visitor: impl "
               "FnMut(&'static str)) {\n";
    visit_rust_fields<Type>([&]<class, class>(const auto&, const std::string& member) {
      output_ << "        if self." << member << " != other." << member << " { visitor(\"" << member
              << "\"); }\n";
    });
    output_ << "    }\n}\n\n";
  }

  /// Publish metadata structs and accumulated type and field facts for frontend inspection.
  void EmitMetadata() {
    writer.define("module", "REFLECTED_TYPE_FACTS", "generated reflected type metadata");
    writer.define("module", "REFLECTED_FIELD_FACTS", "generated reflected field metadata");
    output_ << "#[derive(Debug, Clone, Copy, PartialEq, Eq)]\n";
    emit_metadata_struct(writer, "ReflectedTypeFact", "generated reflected type metadata",
                         {{"name", "&'static str"},
                          {"feature_scope", "&'static [FeatureId]"},
                          {"progress_work", "Option<&'static str>"}});
    output_ << "pub static REFLECTED_TYPE_FACTS: &[ReflectedTypeFact] = &[\n"
            << type_facts_.view() << "];\n#[derive(Debug, Clone, Copy, PartialEq)]\n";
    emit_metadata_struct(writer, "ReflectedFieldFact", "generated reflected field metadata",
                         {{"owner", "&'static str"},
                          {"declaration_owner", "&'static str"},
                          {"name", "&'static str"},
                          {.constraints = ConstraintNames::Compact},
                          {"presentation", "&'static str"},
                          {"operation_state", "Option<OperationStateSemantic>"},
                          {"progress", "Option<ProgressFieldSemantic>"},
                          {"catalog_provider", "Option<&'static str>"}});
    output_ << "pub static REFLECTED_FIELD_FACTS: &[ReflectedFieldFact] = &[\n"
            << field_facts_.view() << "];\n";
  }

private:
  /// Write application value conversion implementations using the supplied encoding and decoding
  /// emitters.
  void EmitCodec(std::string_view name, auto encode, auto decode) {
    output_ << "impl IntoApplicationValue for " << name << " {\n";
    for (const bool transport : {false, true}) {
      const auto method = transport ? "into_application_transport_value" : "into_application_value";
      output_ << "fn " << method << "(self) -> Value { ";
      encode(transport, method);
      output_ << " }\n";
    }
    output_ << "}\nimpl FromApplicationValue for " << name << " {\n";
    for (const bool transport : {false, true}) {
      const auto method = transport ? "from_application_transport_value" : "from_application_value";
      output_ << "fn " << method << "(value: Value) -> Result<Self, String> { ";
      decode(transport, method);
      output_ << " }\n";
    }
    output_ << "}\n\n";
  }

  /// Project variant alternatives and their wire conversions, preserving whether a named wrapper
  /// owns the value.
  template <class Type, class Variant>
  void EmitVariant(const bool wrapped) {
    /// Use canonical variant envelope names when encoding and decoding Rust alternatives.
    namespace cbor = frameworks::serialization;
    const auto name = rust_type<Type>();
    if (!writer.reserve_type<Type>(name))
      return;
    const auto kind_key = std::quoted(cbor::wire::VariantEnvelope::kind_key);
    const auto payload_key = std::quoted(cbor::wire::VariantEnvelope::payload_key);
    const auto visit_alternatives = [](auto emit) {
      schema::Variant<Variant>::Visit([&]<class Alternative>() {
        constexpr auto kind = cbor::ReflectedVariantEnvelope<Variant, Alternative>::kind;
        emit.template operator()<Alternative>(kind, rust_identifier(kind, true));
      });
    };
    schema::Variant<Variant>::Visit([&]<class Alternative>() { EmitType<Alternative>(); });
    output_ << "#[derive(Debug, Clone, PartialEq)]\npub enum " << name << " {\n";
    visit_alternatives([&]<class Alternative>(std::string_view, const std::string& variant) {
      writer.define("enum " + name, variant, native_source<Alternative>());
      output_ << "    " << variant << '(' << rust_type<Alternative>() << "),\n";
    });
    output_ << "}\n";
    EmitCodec(
        name,
        [&](bool transport, const char* method) {
          if (wrapped)
            output_ << "let value = ";
          output_ << "match self {\n";
          visit_alternatives([&]<class>(std::string_view kind, const std::string& variant) {
            output_ << "    Self::" << variant << "(value) => Value::Object(vec![(" << kind_key
                    << ".into(), Value::Text(" << std::quoted(kind) << ".into())), (" << payload_key
                    << ".into(), value." << method << "())]),\n";
          });
          output_ << '}';
          if (wrapped)
            output_ << (transport ? "; Value::Array(vec![value])"
                                  : "; Value::Object(vec![(\"value\".into(), value)])");
        },
        [&](bool transport, const char* method) {
          if (wrapped && transport)
            output_
                << "let mut wrapper = crate::application_codec::transport_fields(value, 1)?; "
                   "let mut fields = object(wrapper.next().ok_or(\"missing variant field\")?)?; ";
          else if (wrapped)
            output_
                << "let mut wrapper = object(value)?; "
                   "let mut fields = object(take_field(&mut wrapper, \"value\")?)?; "
                   "if !wrapper.is_empty() { return Err(\"unknown named variant field\".into()) } ";
          else
            output_ << "let mut fields = object(value)?; ";
          output_ << "let kind = take_field(&mut fields, " << kind_key << ")?; "
                  << "let Value::Text(name) = kind else { return Err(\"variant kind must be "
                     "text\".into()) }; "
                  << "let value = take_field(&mut fields, " << payload_key << ")?; "
                  << "if !fields.is_empty() { return Err(\"unknown variant field\".into()) } "
                  << "match name.as_str() {\n";
          visit_alternatives([&]<class>(std::string_view kind, const std::string& variant) {
            output_ << "    " << std::quoted(kind) << " => Ok(Self::" << variant
                    << "(FromApplicationValue::" << method << "(value)?)),\n";
          });
          output_ << "    _ => Err(\"unknown variant\".into()), }";
        });
  }

  /// Collect validated workflow scope and reflected field semantics, rejecting competing catalog
  /// providers.
  template <class Type>
  void CollectMetadata(const std::string& name) {
    /// Query reflected workflow and progress annotations at the declaring type.
    namespace workflow = contracts::reflection;
    constexpr auto scope = workflow::reflected_workflow_policy<Type>();
    static_assert(!scope || scope->valid(), "reachable type has invalid feature scope");
    type_facts_ << "ReflectedTypeFact { name: \"" << name << "\", feature_scope: ";
    emit_workflows(type_facts_, scope.value_or(workflow::ReflectedWorkflowPolicy{}));
    type_facts_ << ", progress_work: None },\n";
    reflect::visit_owned_record_fields<Type>([&]<class Owner, class Declaration>(const auto& fact) {
      std::string operation_state = "None";
      std::string progress = "None";
      std::string catalog = "None";
      Declaration::VisitAnnotations([&]<class Annotation>(const Annotation& annotation) {
        /// Concrete annotation used to select operation state, progress or catalog handling.
        using A = std::remove_cvref_t<Annotation>;
        if constexpr (std::same_as<A, contracts::reflection::OperationStateField>) {
          operation_state =
              "Some(OperationStateSemantic::" + rust_variant(annotation.semantic) + ")";
        } else if constexpr (std::same_as<A, contracts::reflection::ProgressField>) {
          progress = "Some(ProgressFieldSemantic::" + rust_variant(annotation.semantic) + ")";
        } else if constexpr (reflect::is_catalog_provider_annotation<A>) {
          /// Catalog type named by the field's single provider annotation.
          using Provider = typename A::provider_type;
          if (catalog != "None")
            throw std::logic_error("reachable field has duplicate catalog providers");
          catalog = "Some(\"" + std::string(reflect::type_name<Provider>()) + "\")";
        }
      });
      field_facts_ << "ReflectedFieldFact { owner: \"" << name << "\", declaration_owner: \""
                   << frameworks::serialization::reflected_schema_type_name<Owner>()
                   << "\", name: \"" << fact.member_name << "\", ";
      emit_constraint_fields(field_facts_, fact.constraint, ConstraintNames::Compact);
      field_facts_ << ", presentation: \"" << reflect::enum_name(fact.presentation)
                   << "\", operation_state: " << operation_state << ", progress: " << progress
                   << ", catalog_provider: " << catalog << " },\n";
    });
  }
};
}  // namespace mmltk::controller::browser::binding
