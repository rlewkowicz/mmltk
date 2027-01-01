#pragma once
#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <iomanip>
#include <ios>
#include <limits>
#include <map>
#include <meta>
#include <optional>
#include <ostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include "mmltk/frameworks/reflection/member_path.h"
#include "controller/browser/schema/value_schema.h"
#include "frameworks/reflection/field_policy.h"
#include "frameworks/reflection/record_projection.h"
#include "frameworks/reflection/reflected_field_policy.h"
#include "frameworks/reflection/reflection_metadata.h"
#include "frameworks/serialization/cbor_wire.h"
#include "frameworks/serialization/reflected_cbor.h"

namespace mmltk::controller::browser {
/// Borrow the final component of a qualified native spelling.
[[nodiscard]] inline std::string_view unqualified_name(std::string_view source) {
  const auto separator = source.rfind("::");
  return separator == std::string_view::npos ? source : source.substr(separator + 2U);
}

/// Remove native qualification and separators, optionally capitalize components and escape keywords
/// and invalid starts.
[[nodiscard]] inline std::string rust_identifier(std::string_view source, const bool upper) {
  std::string result;
  bool capitalize = upper;
  for (const unsigned char byte : unqualified_name(source)) {
    if (!std::isalnum(byte)) {
      capitalize = upper;
      continue;
    }
    char character = static_cast<char>(byte);
    if (capitalize)
      character = static_cast<char>(std::toupper(byte));
    result.push_back(character);
    capitalize = false;
  }
  if (result.empty() || std::isdigit(static_cast<unsigned char>(result.front())))
    result.insert(result.begin(), '_');
  static constexpr std::array keywords{
    "as",      "async",  "await",    "become", "box",    "break", "const",  "continue", "crate",
    "do",      "dyn",    "else",     "enum",   "extern", "false", "final",  "fn",       "for",
    "gen",     "if",     "impl",     "in",     "let",    "loop",  "macro",  "match",    "mod",
    "move",    "mut",    "override", "priv",   "pub",    "ref",   "return", "self",     "Self",
    "static",  "struct", "super",    "trait",  "true",   "try",   "type",   "typeof",   "unsafe",
    "unsized", "use",    "virtual",  "where",  "while",  "yield",
  };
  if (std::ranges::find(keywords, result) != keywords.end())
    result.push_back('_');
  return result;
}

/// Buffer a generated Rust section so a failed intermediate write cannot publish a partial
/// fragment.
class ApplicationBindingSection final : public std::ostringstream {
public:
  /// Enable exceptions for failed or bad stream operations from the first write.
  ApplicationBindingSection() { exceptions(std::ios::badbit | std::ios::failbit); }
};

/// Derive a Rust case name from the reflected enum spelling.
template <class Enum>
[[nodiscard]] std::string rust_variant(Enum value) {
  return rust_identifier(frameworks::reflection::enum_name(value), true);
}

/// Combine system and endpoint names to distinguish request encoders across owners.
template <class Endpoint>
[[nodiscard]] std::string application_encoder_name() {
  return "encode_" + rust_identifier(Endpoint::system_cell::name, false) + "_" +
         rust_identifier(Endpoint::name, false);
}

/// Normalize relation names to lowercase after applying the Rust identifier rules.
[[nodiscard]] inline std::string rust_relation_identifier(std::string_view source) {
  auto result = rust_identifier(source, false);
  std::ranges::transform(result, result.begin(),
                         [](unsigned char byte) { return static_cast<char>(std::tolower(byte)); });
  return result;
}

/// Form an uppercase underscore-separated constant name from the final native component.
[[nodiscard]] inline std::string rust_constant_identifier(std::string_view source) {
  source = unqualified_name(source);
  std::string result;
  for (std::size_t index = 0U; index < source.size(); ++index) {
    const unsigned char byte = source[index];
    if (!std::isalnum(byte)) {
      if (!result.empty() && result.back() != '_')
        result.push_back('_');
      continue;
    }
    if (std::isupper(byte) && !result.empty() && result.back() != '_' && index != 0U &&
        std::islower(static_cast<unsigned char>(source[index - 1U])))
      result.push_back('_');
    result.push_back(static_cast<char>(std::toupper(byte)));
  }
  if (result.empty() || std::isdigit(static_cast<unsigned char>(result.front())))
    result.insert(result.begin(), '_');
  return result;
}

/// Translate dotted member names one segment at a time, optionally prefixing the first access with
/// a dot.
[[nodiscard]] inline std::string rust_field_path(std::string_view path, bool leading_dot = true) {
  std::string result;
  while (!path.empty()) {
    const auto separator = path.find('.');
    if (leading_dot)
      result += '.';
    result += rust_identifier(path.substr(0U, separator), false);
    if (separator == std::string_view::npos)
      break;
    path.remove_prefix(separator + 1U);
    leading_dot = true;
  }
  return result;
}

/// Resolve a reflected accessor against its root and return the corresponding relative Rust field
/// path.
template <class Root, auto Path>
[[nodiscard]] std::string rust_member_path() {
  constexpr auto path = frameworks::reflection::reflected_member_path<Root, Path>();
  return rust_field_path(path.view(), false);
}

/// Split into declaration-order slots, rejecting duplicate keys and reporting the first unknown
/// name. Named objects and server records use the same order as positional transport.
template <class Record>
void emit_named_field_split(std::ostream& output) {
  constexpr auto names = frameworks::reflection::record_field_names<Record>();
  static_assert(frameworks::reflection::unique_record_field_names<Record>());
  output << "let ([";
  for (std::size_t i = 0; i < names.size(); ++i)
    output << "__slot" << i << ',';
  output << "], __unknown) = split_fields::<" << names.size() << ">(value, |key| match key {\n";
  for (std::size_t i = 0; i < names.size(); ++i)
    output << std::quoted(names[i]) << " => Some(" << i << "),\n";
  output << "_ => None })?;\n";
}
/// Recognize a wrapper whose value member carries exactly its declared variant type.
template <class Type>
concept NamedVariant =
    requires(Type value) {
      typename Type::variant_type;
      value.value;
    } && application_schema_detail::Variant<typename Type::variant_type>::value &&
    std::same_as<std::remove_cvref_t<decltype(std::declval<Type>().value)>,
                 typename Type::variant_type>;

/// Derive a Rust type spelling recursively for a supported runtime or catalog value. Unsupported
/// categories fail compilation.
template <class Value>
[[nodiscard]] std::string rust_type() {
  /// Classify boundary shapes using the canonical application schema traits.
  namespace schema = application_schema_detail;
  /// Underlying value after removing reference and top-level qualifiers.
  using Type = std::remove_cvref_t<Value>;
  static_assert(
      schema::runtime_boundary_projectable<Type>() || schema::catalog_boundary_projectable<Type>(),
      "Rust spelling requested for a type outside the canonical application schema categories");
  if constexpr (std::same_as<Type, void>)
    return "()";
  else if constexpr (std::same_as<Type, bool>)
    return "bool";
  else if constexpr (std::same_as<Type, float>)
    return "f32";
  else if constexpr (std::same_as<Type, double>)
    return "f64";
  else if constexpr (std::same_as<Type, std::string> || std::same_as<Type, std::filesystem::path>)
    return "String";
  else if constexpr (std::same_as<Type, std::string_view>)
    return "Cow<'static, str>";
  else if constexpr (std::same_as<Type, std::byte> || std::same_as<Type, std::uint8_t>)
    return "u8";
  else if constexpr (std::same_as<Type, std::uint16_t>)
    return "u16";
  else if constexpr (std::same_as<Type, std::uint32_t>)
    return "u32";
  else if constexpr (std::same_as<Type, std::uint64_t>)
    return "u64";
  else if constexpr (std::same_as<Type, std::int8_t> || std::same_as<Type, char>)
    return "i8";
  else if constexpr (std::same_as<Type, std::int16_t>)
    return "i16";
  else if constexpr (std::same_as<Type, std::int32_t>)
    return "i32";
  else if constexpr (std::same_as<Type, std::int64_t>)
    return "i64";
  else if constexpr (std::same_as<Type, frameworks::serialization::wire::Value> ||
                     std::same_as<Type, frameworks::serialization::wire::FlatValue>)
    return "Value";
  else if constexpr (schema::Optional<Type>::value)
    return "Option<" + rust_type<typename schema::Optional<Type>::value_type>() + ">";
  else if constexpr (schema::ByteSequence<Type>::value) {
    if constexpr (schema::ByteSequence<Type>::extent == 0U)
      return "crate::application_codec::ByteBuffer";
    else
      return "crate::application_codec::ByteArray<" +
             std::to_string(schema::ByteSequence<Type>::extent) + ">";
  } else if constexpr (schema::Sequence<Type>::value) {
    /// Native item projected recursively for a fixed array or growable list.
    using Element = typename schema::Sequence<Type>::value_type;
    if constexpr (schema::Sequence<Type>::extent != 0U && schema::StaticArray<Type>::value)
      return "[" + rust_type<Element>() + "; " + std::to_string(schema::Sequence<Type>::extent) +
             "]";
    else
      return "Vec<" + rust_type<Element>() + ">";
  } else if constexpr (schema::Variant<Type>::value && !NamedVariant<Type>) {
    std::string result;
    schema::Variant<Type>::Visit([&]<class Alternative>() {
      if (!result.empty())
        result += "Or";
      result += rust_type<Alternative>();
    });
    return result + "Variant";
  } else
    return rust_identifier(frameworks::serialization::reflected_schema_type_name<Type>(), true);
}

/// Return the compiler's display spelling to identify the origin of a generated symbol.
template <class Type>
[[nodiscard]] std::string native_source() {
  return std::string(std::meta::display_string_of(^^Type));
}

/// Coordinate Rust output and detect collisions between declarations that normalize to the same
/// name.
class ApplicationBindingWriter final {
  /// Pair a generated scope with a local name so different scopes can reuse names.
  using Symbol = std::pair<std::string, std::string>;

public:
  /// Borrow the destination stream throughout one binding generation pass.
  explicit ApplicationBindingWriter(std::ostream& output) : output_(output) {}

  /// Keep the symbol registry unique to this generation pass.
  ApplicationBindingWriter(const ApplicationBindingWriter&) = delete;
  /// Prevent replacing a populated registry with another writer's definitions.
  ApplicationBindingWriter& operator=(const ApplicationBindingWriter&) = delete;

  /// Borrow the destination for the next generated fragment.
  [[nodiscard]] std::ostream& output() const noexcept { return output_; }

  /// Reserve a scoped name. Return false for a repeat visit from the same source and throw on a
  /// conflicting origin.
  [[nodiscard]] bool reserve(std::string_view scope, std::string_view symbol,
                             std::string_view source) {
    const auto [entry, inserted] = symbols_.try_emplace(Symbol{scope, symbol}, source);
    if (inserted)
      return true;
    if (entry->second == source)
      return false;
    throw std::logic_error("Rust symbol collision in " + std::string(scope) + " for `" +
                           std::string(symbol) + "` between `" + entry->second + "` and `" +
                           std::string(source) + "`");
  }

  /// Reserve a module type using its native spelling to recognize repeated traversal.
  template <class Type>
  [[nodiscard]] bool reserve_type(std::string_view name) {
    return reserve("module", name, native_source<Type>());
  }

  /// Require a new definition and reject even a second emission from the same origin.
  void define(std::string_view scope, std::string_view symbol, std::string_view source) {
    if (!reserve(scope, symbol, source))
      throw std::logic_error("duplicate Rust definition in " + std::string(scope) + " for `" +
                             std::string(symbol) + "` from `" + std::string(source) + "`");
  }

  /// Register a public module function and begin its signature, optionally as a constant function.
  [[nodiscard]] std::ostream& function(std::string_view name, std::string_view source,
                                       bool constant = false) {
    define("module", name, source);
    return output_ << (constant ? "pub const fn " : "pub fn ") << name;
  }

private:
  /// Caller-owned stream receiving completed declarations.
  std::ostream& output_;
  /// First native origin for each reserved name, retained for collision diagnostics.
  std::map<Symbol, std::string> symbols_;
};

/// Emit a finite double with enough precision for round trips. Restore stream flags and precision
/// after writing.
inline void emit_rust_float_literal(std::ostream& output, const long double value) {
  const double projected = static_cast<double>(value);
  if (!std::isfinite(projected))
    throw std::logic_error("generated Rust floating constraint must be finite");
  const std::ios_base::fmtflags prior_flags = output.flags();
  const std::streamsize prior_precision = output.precision();
  output << std::setprecision(std::numeric_limits<double>::max_digits10) << std::showpoint
         << projected << std::noshowpoint;
  output.flags(prior_flags);
  output.precision(prior_precision);
}
/// Choose the spelling for size constraints in generated Rust metadata.
enum class ConstraintNames {
  /// Use abbreviated names for byte bounds and item capacity.
  Compact,
  /// Keep full native field names for settings access.
  Settings
};

/// Project constraints in declaration order, folding numeric presence flags into optional bounds.
template <class Visitor>
void visit_constraint_fields(ConstraintNames names, Visitor&& visitor) {
  /// Native constraint record supplying field order and meanings.
  using Policy = frameworks::reflection::FieldConstraint;
  frameworks::reflection::visit_materialized_members<Policy>([&]<class Field>(const auto& fact) {
    /// Member type used to choose the Rust scalar or optional representation.
    using Type = typename Field::member_type;
    constexpr auto member = Field::pointer;
    auto name = fact.member_name;
    if constexpr (std::same_as<Type, bool>) {
      if constexpr (member != &Policy::has_minimum && member != &Policy::has_maximum)
        visitor.template operator()<member>(name, "bool");
    } else if constexpr (std::same_as<Type, long double>) {
      static_assert(member == &Policy::minimum || member == &Policy::maximum,
                    "new numeric constraint needs its presence flag");
      constexpr auto present =
          member == &Policy::minimum ? &Policy::has_minimum : &Policy::has_maximum;
      visitor.template operator()<member, present>(name, "Option<f64>");
    } else {
      static_assert(std::same_as<Type, std::size_t>, "unsupported Rust constraint scalar");
      if (names == ConstraintNames::Compact) {
        if constexpr (member == &Policy::minimum_bytes)
          name = "min_bytes";
        if constexpr (member == &Policy::maximum_bytes)
          name = "max_bytes";
        if constexpr (member == &Policy::maximum_items)
          name = "max_items";
      }
      visitor.template operator()<member>(name, "usize");
    }
  });
}

/// Specify either an explicit metadata member or an expanded set of field constraints.
struct MetadataField {
  /// Public Rust member spelling when no constraint expansion is requested.
  std::string_view name{};
  /// Rust type expression for an explicit metadata member.
  std::string_view type{};
  /// When present, expand the native constraint fields using the selected naming convention.
  std::optional<ConstraintNames> constraints{};
};

/// Reserve the record and each public member, then append the completed Rust struct with any
/// supplied generics.
inline void emit_metadata_struct(ApplicationBindingWriter& writer, std::string_view record,
                                 std::string_view source,
                                 std::initializer_list<MetadataField> fields,
                                 std::string_view generics = {}) {
  writer.define("module", record, source);
  const auto scope = "struct " + std::string(record);
  ApplicationBindingSection output;
  output << "pub struct " << record << generics << " { ";
  bool first = true;
  const auto emit = [&](std::string_view name, std::string_view type, const std::string& origin) {
    writer.define(scope, name, origin);
    if (!first)
      output << ", ";
    first = false;
    output << "pub " << name << ": " << type;
  };
  for (const auto& field : fields) {
    if (field.constraints) {
      visit_constraint_fields(*field.constraints,
                              [&]<auto...>(std::string_view name, std::string_view type) {
                                emit(name, type, "field constraint " + std::string(name));
                              });
    } else {
      emit(field.name, field.type, std::string(source) + "." + std::string(field.name));
    }
  }
  output << " }\n";
  writer.output() << output.view();
}

/// Register an integral module constant and write its value with the selected Rust type.
void emit_budget(ApplicationBindingWriter& writer, std::string_view name, std::integral auto value,
                 std::string_view source = "canonical wire budget",
                 std::string_view type = "usize") {
  writer.define("module", name, source);
  writer.output() << "pub const " << name << ": " << type << " = " << value << ";\n";
}

/// Write one constraint initializer, preserving absent numeric bounds and checking present floats.
inline void emit_constraint_fields(std::ostream& output,
                                   const frameworks::reflection::FieldConstraint& constraint,
                                   ConstraintNames names) {
  bool first = true;
  visit_constraint_fields(
      names, [&]<auto Member, auto Present = nullptr>(std::string_view name, std::string_view) {
        if (!first)
          output << ", ";
        first = false;
        output << name << ": ";
        const auto value = constraint.*Member;
        if constexpr (Present != nullptr) {
          if (constraint.*Present) {
            output << "Some(";
            emit_rust_float_literal(output, value);
            output << ')';
          } else {
            output << "None";
          }
        } else if constexpr (std::same_as<std::remove_cv_t<decltype(value)>, bool>) {
          output << (value ? "true" : "false");
        } else {
          output << value;
        }
      });
}

/// Emit settings constraint initializers that copy each value from the current receiver.
inline void emit_constraint_copy(std::ostream& output) {
  visit_constraint_fields(ConstraintNames::Settings,
                          [&]<auto...>(std::string_view name, std::string_view) {
                            output << ", " << name << ": self." << name;
                          });
}

/// Build borrowing Rust methods from a single sequence of corresponding source and target paths.
class BorrowedRecordProjection final {
public:
  /// Select the copy and comparison method names. An empty name suppresses that operation.
  explicit BorrowedRecordProjection(std::string_view copy, std::string_view matches = {})
      : copy_(copy), matches_(matches) {}

  /// Append enabled clone assignments and equality tests for one mapped member.
  void add(const std::string_view member, const std::string_view target) {
    if (!copy_.empty())
      apply_ << "target." << target << " = self." << member << ".clone();\n";
    if (!matches_.empty())
      compare_ << " && self." << member << " == source." << target << "\n";
  }

  /// Register and emit the requested methods, optionally adding a consuming assignment body.
  template <class Record, class Target = Record>
  void emit(ApplicationBindingWriter& writer,
            const std::optional<std::string_view> consume = {}) const {
    if (copy_.empty() && matches_.empty() && !consume)
      return;
    const auto record = rust_type<Record>();
    const auto target = rust_type<Target>();
    const auto source = native_source<Record>() + " field projection " + target;
    if (!copy_.empty())
      writer.define("impl " + record, copy_, source + " copy");
    if (!matches_.empty())
      writer.define("impl " + record, matches_, source + " comparison");
    if (consume)
      writer.define("impl " + record, "apply_into", source + " move");
    auto& output = writer.output();
    output << "impl " << record << " { ";
    if (!copy_.empty())
      output << "pub fn " << copy_ << "(&self, target: &mut " << target << ") {\n"
             << apply_.view() << "}\n";
    if (consume)
      output << "pub fn apply_into(self, target: &mut " << target << ") {\n" << *consume << "}\n";
    if (!matches_.empty())
      output << "pub fn " << matches_ << "(&self, source: &" << target << ") -> bool { true\n"
             << compare_.view() << "}";
    output << " }\n";
  }

private:
  /// Method name for cloning the selected fields into an existing destination.
  std::string copy_;
  /// Method name for comparing the selected fields against a borrowed source.
  std::string matches_;
  /// Accumulated assignments that leave the borrowed receiver intact.
  ApplicationBindingSection apply_;
  /// Accumulated equality clauses for corresponding fields.
  ApplicationBindingSection compare_;
};

/// Emit equality over the fields selected by a native comparison declaration.
template <class Comparison>
void emit_record_comparison(ApplicationBindingWriter& writer, std::string_view method) {
  BorrowedRecordProjection projection({}, method);
  Comparison::visit([&]<class>(const auto& fact) {
    const auto member = rust_identifier(fact.member_name, false);
    projection.add(member, member);
  });
  projection.emit<typename Comparison::record_type>(writer);
}

/// Generate the projected Rust conversion together with clone, move and comparison methods from one
/// reflected field mapping.
template <class Source, class Target>
void emit_record_projection(ApplicationBindingWriter& writer) {
  const auto source = rust_type<Source>();
  const auto target = rust_type<Target>();
  auto& output = writer.output();
  output << "impl From<&" << source << "> for " << target << " { fn from(source: &" << source
         << ") -> Self { Self {\n";
  BorrowedRecordProjection borrowed("apply_to", "matches_snapshot");
  ApplicationBindingSection consume;
  frameworks::reflection::visit_record_projection<Target, Source>(
      [&]<class, class>(const auto& destination, const auto& origin) {
        const auto to = rust_identifier(destination.member_name, false);
        const auto from = rust_identifier(origin.member_name, false);
        output << to << ": source." << from << ".clone(),\n";
        borrowed.add(to, from);
        consume << "target." << from << " = self." << to << ";\n";
      });
  output << "} } }\n";
  borrowed.emit<Target, Source>(writer, consume.view());
}
}  // namespace mmltk::controller::browser
