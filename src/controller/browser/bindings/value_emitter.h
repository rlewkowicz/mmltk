#pragma once
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iomanip>
#include <ostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <variant>
#include "binding_writer.h"
#include "controller/browser/schema/value_schema.h"
#include "frameworks/reflection/field_policy.h"
#include "frameworks/reflection/record_projection.h"
#include "frameworks/reflection/reflected_field_policy.h"
#include "frameworks/reflection/reflection_metadata.h"
#include "frameworks/serialization/cbor_wire.h"
#include "frameworks/serialization/reflected_cbor.h"

namespace mmltk::controller::browser::binding {
/// Use materialized member and enumeration declarations for Rust value projection.
namespace reflect = frameworks::reflection;
/// Identify schema-supported scalars, optional values and sequence shapes.
namespace schema = application_schema_detail;
/// Recognize scalar and string-view leaves handled without expanding a reflected record.
template <class Type>
inline constexpr bool builtin_value =
    schema::runtime_scalar_projectable<Type>() || std::same_as<Type, std::string_view>;

/// Emit a Rust constructor for each dynamic value, recursively writing array elements and object
/// entries.
inline void emit_rust_value(std::ostream& output,
                            const frameworks::serialization::wire::Value& value) {
  /// Wire representation supplying the supported dynamic alternatives.
  using Value = frameworks::serialization::wire::Value;
  std::visit(
      [&]<class Storage>(const Storage& storage) {
        /// Selected storage alternative used to choose the generated Rust constructor.
        using Type = std::remove_cvref_t<Storage>;
        if constexpr (std::same_as<Type, std::monostate>) {
          output << "Value::Null";
        } else if constexpr (std::same_as<Type, bool>) {
          output << (storage ? "Value::Bool(true)" : "Value::Bool(false)");
        } else if constexpr (std::same_as<Type, std::int64_t>) {
          output << "Value::Signed(" << storage << ')';
        } else if constexpr (std::same_as<Type, std::uint64_t>) {
          output << "Value::Unsigned(" << storage << ')';
        } else if constexpr (std::same_as<Type, double>) {
          output << "Value::Float(" << std::showpoint << storage << std::noshowpoint << ')';
        } else if constexpr (std::same_as<Type, std::string>) {
          output << "Value::Text(" << std::quoted(storage) << ".into())";
        } else if constexpr (std::same_as<Type, Value::Bytes>) {
          output << "Value::Bytes(vec![";
          for (const std::byte byte : storage)
            output << static_cast<unsigned int>(std::to_integer<std::uint8_t>(byte)) << ',';
          output << "])";
        } else if constexpr (std::same_as<Type, Value::Array>) {
          output << "Value::Array(vec![";
          for (const auto& item : storage) {
            emit_rust_value(output, item);
            output << ',';
          }
          output << "])";
        } else {
          output << "Value::Object(vec![";
          for (const auto& [name, item] : storage) {
            output << '(' << std::quoted(name) << ".into(),";
            emit_rust_value(output, item);
            output << "),";
          }
          output << "])";
        }
      },
      value.storage);
}

/// Emit a native catalog entry as a typed Rust value expression.
template <class Value>
void emit_catalog_value(std::ostream& output, const Value& value) {
  /// Unqualified catalog value type used to select literal or aggregate emission.
  using Type = std::remove_cvref_t<Value>;
  static_assert(schema::catalog_boundary_projectable<Type>(),
                "catalog value is outside the canonical static catalog category");
  if constexpr (std::same_as<Type, bool>) {
    output << (value ? "true" : "false");
  } else if constexpr (std::is_enum_v<Type>) {
    output << rust_type<Type>() << "::" << rust_variant(value);
  } else if constexpr (std::same_as<Type, std::string_view>) {
    output << "Cow::Borrowed(" << std::quoted(value) << ')';
  } else if constexpr (std::is_floating_point_v<Type>) {
    emit_rust_float_literal(output, value);
    if constexpr (std::same_as<Type, float>)
      output << "f32";
  } else if constexpr (std::is_integral_v<Type>) {
    if constexpr (std::is_signed_v<Type>)
      output << static_cast<std::int64_t>(value);
    else
      output << static_cast<std::uint64_t>(value);
  } else if constexpr (schema::Optional<Type>::value) {
    if (value) {
      output << "Some(";
      emit_catalog_value(output, *value);
      output << ')';
    } else {
      output << "None";
    }
  } else if constexpr (schema::Sequence<Type>::value) {
    output << '[';
    for (const auto& item : value) {
      emit_catalog_value(output, item);
      output << ',';
    }
    output << ']';
  } else if constexpr (schema::ReflectedObject<Type>) {
    output << rust_type<Type>() << " { ";
    reflect::visit_record_fields<Type>([&]<class Declaration>(const auto& fact) {
      output << rust_identifier(fact.member_name, false) << ": ";
      emit_catalog_value(output, value.*Declaration::pointer);
      output << ", ";
    });
    output << '}';
  } else {
    static_assert(!sizeof(Type), "unsupported reflected catalog row field type");
  }
}

/// Return false for an already emitted native enum. Otherwise reserve its variants and write the
/// Rust declaration.
template <class Type>
bool emit_enum_declaration(ApplicationBindingWriter& writer, const std::string& name) {
  auto& output = writer.output();
  if (!writer.reserve_type<Type>(name))
    return false;
  output << "#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]\npub enum " << name << " {\n";
  for (const auto entry : reflect::enum_entries<Type>()) {
    const auto variant = rust_identifier(entry.name, true);
    writer.define("enum " + name, variant, native_source<Type>() + "::" + std::string(entry.name));
    output << "    " << variant << ",\n";
  }
  output << "}\n";
  return true;
}

/// Visit reflected fields with their declaration facts and normalized Rust member names.
template <class Type, class Visitor>
void visit_rust_fields(Visitor&& visitor) {
  reflect::visit_record_fields<Type>([&]<class Declaration>(const auto& fact) {
    /// Storage type of the current declaration passed to the Rust field visitor.
    using Field = typename Declaration::member_type;
    visitor.template operator()<Field, Declaration>(fact, rust_identifier(fact.member_name, false));
  });
}

/// Emit Rust validation for the declared field policy, checking an optional only when present.
template <class Field>
void emit_constraint(std::ostream& output, const std::string& member,
                     const reflect::FieldConstraint constraint) {
  /// Normalized member type used to choose the applicable generated checks.
  using Type = std::remove_cvref_t<Field>;
  if (constraint == reflect::FieldConstraint{})
    return;
  if constexpr (schema::Optional<Type>::value) {
    output << "if let Some(present) = &" << member << " {\n";
    emit_constraint<typename schema::Optional<Type>::value_type>(output, "(*present)", constraint);
    output << "}\n";
  } else {
    if (constraint.finite)
      output << "if !" << member << ".is_finite() { return Err(\"non-finite field " << member
             << "\".into()) }\n";
    if (constraint.has_minimum) {
      output << "if " << member << " < ";
      emit_rust_float_literal(output, constraint.minimum);
      output << " as _ { return Err(\"field below minimum\".into()) }\n";
    }
    if (constraint.has_maximum) {
      output << "if " << member << " > ";
      emit_rust_float_literal(output, constraint.maximum);
      output << " as _ { return Err(\"field above maximum\".into()) }\n";
    }
    if constexpr (std::same_as<Type, frameworks::serialization::wire::FlatValue> ||
                  std::same_as<Type, frameworks::serialization::wire::Value>) {
      if (constraint.maximum_bytes != 0U || constraint.maximum_items != 0U)
        output << "if check_application_value(&" << member << ", " << constraint.maximum_bytes
               << ", " << constraint.maximum_items
               << ", MAX_INTENT_VALUE_DEPTH, false).is_err() { return Err(\"dynamic field capacity "
                  "exceeded\".into()) }\n";
    } else if constexpr (std::same_as<Type, std::string> ||
                         std::same_as<Type, std::filesystem::path>) {
      if (constraint.minimum_bytes != 0U)
        output << "if " << member << ".len() < " << constraint.minimum_bytes
               << " { return Err(\"field byte minimum not met\".into()) }\n";
      if (constraint.maximum_bytes != 0U)
        output << "if " << member << ".len() > " << constraint.maximum_bytes
               << " { return Err(\"field byte capacity exceeded\".into()) }\n";
    } else if constexpr (schema::Sequence<Type>::value) {
      if (constraint.maximum_items != 0U)
        output << "if " << member << ".len() > " << constraint.maximum_items
               << " { return Err(\"field item capacity exceeded\".into()) }\n";
      if constexpr (reflect::kTextSequence<Type>) {
        if (constraint.maximum_bytes != 0U) {
          output << "for item in &" << member << " {\n";
          emit_constraint<typename schema::Sequence<Type>::value_type>(output, "item", constraint);
          output << "}\n";
        }
      }
    }
  }
}

/// Generate a typed constructor through the native reflected default, rejecting unsupported values
/// and reusing existing definitions.
template <class Value>
void emit_default_function(ApplicationBindingWriter& writer, std::ostream& output,
                           const std::string& function, const std::string& source,
                           std::string_view type, const Value& value) {
  if (!writer.reserve("module", function, source))
    return;
  auto encoded = frameworks::serialization::reflected_value(value);
  if (!encoded)
    throw std::logic_error("unsupported " + source);
  output << "pub fn " << function << "() -> Result<" << type
         << ", String> { FromApplicationValue::from_application_value(";
  emit_rust_value(output, *encoded);
  output << ") }\n";
}

/// Expose the native default-constructed authoring value under a type-derived function name.
template <class Value>
void emit_authoring_default(ApplicationBindingWriter& writer) {
  const auto type = rust_type<Value>();
  emit_default_function(writer, writer.output(), "default_" + rust_relation_identifier(type),
                        "native authoring default " + type, type, Value{});
}

/// Generate a Rust feature predicate by evaluating native applicability for each declared feature.
template <class Feature, class Predicate>
void emit_feature_applicability(ApplicationBindingWriter& writer, std::string_view scope,
                                std::string_view function, std::string_view source,
                                Predicate allowed) {
  auto& output = writer.output();
  writer.define(scope, function, source);
  output << "pub const fn " << function << "(workflow: FeatureId) -> bool { match workflow {\n";
  for (const auto entry : reflect::enum_entries<Feature>())
    output << "FeatureId::" << rust_identifier(entry.name, true) << " => "
           << (allowed(entry.value) ? "true" : "false") << ",\n";
  output << "} }\n";
}

/// Write the workflow membership represented by a reflected policy.
template <class Policy>
void emit_workflows(std::ostream& output, const Policy& policy) {
  output << "&[";
  for (std::size_t index = 0U; index < policy.count; ++index) {
    if (index != 0U)
      output << ", ";
    output << "FeatureId::" << rust_variant(policy.workflows[index]);
  }
  output << "]";
}
}  // namespace mmltk::controller::browser::binding
