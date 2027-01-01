#pragma once
#include <array>
#include <bitset>
#include <charconv>
#include <cmath>
#include <concepts>
#include <cstddef>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <format>
#include <functional>
#include <meta>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>
#include "mmltk/frameworks/reflection/member_path.h"
#include "field_policy.h"
#include "reflected_field_policy.h"
#include "reflection_metadata.h"

namespace mmltk::frameworks::reflection {
/// Distinguish argument failures and command outcomes without parsing diagnostic text.
enum class ParseErrorCode : unsigned char {
  /// No named descriptor or available positional slot accepted the token.
  UnknownOption,
  /// An option needed a separate argument but reached the end or the positional separator.
  MissingValue,
  /// A required descriptor received neither an explicit argument nor an environment value.
  MissingRequired,
  /// A nonrepeatable descriptor appeared twice, possibly under different spellings.
  DuplicateOption,
  /// Explicit flag text fell outside the accepted boolean spellings.
  InvalidBoolean,
  /// The integer token was malformed, out of range or only partly consumed.
  InvalidInteger,
  /// Floating-point conversion failed, left trailing text or produced a nonfinite value.
  InvalidFiniteNumber,
  /// A value, enum choice, policy limit or descriptor capacity was rejected.
  InvalidValue,
  /// Command selection failed. The option parser handles only a selected command's arguments.
  UnknownCommand,
  /// A request for command help, handled outside ordinary descriptor parsing.
  Help,
};

/// Own a diagnostic that can be returned through std::expected or thrown by parse_or_throw.
struct ParseError final : std::runtime_error {
  /// Category available to callers independently of the human-readable message.
  ParseErrorCode code;
  /// Copy of the offending spelling or value. May be empty for a command-wide error.
  std::string token;

  /// Copy error_token and detail so the exception and its what() message outlive the input
  /// views.
  ParseError(ParseErrorCode error_code, const std::string_view error_token,
             const std::string_view detail)
      : std::runtime_error(std::string(detail)), code(error_code), token(error_token) {}
};

/// Fixed number of descriptor positions representable by one command's presence bits.
inline constexpr std::size_t kMaximumCommandOptions = 128U;

/// Record explicit arguments by descriptor ordinal. Aliases and negations use the same bit as
/// the primary spelling.
class PresenceSet final {
public:
  /// Check a zero-based descriptor position. The index must be below kMaximumCommandOptions.
  [[nodiscard]] constexpr bool test(const std::size_t index) const noexcept {
    return bits_.test(index);
  }

  /// Mark an in-range descriptor position supplied. Repeated writes leave the bit set.
  constexpr void set(const std::size_t index) noexcept { bits_.set(index); }

private:
  /// Initially clear storage shared by all spellings of each option.
  std::bitset<kMaximumCommandOptions> bits_{};
};

/// Describe how a token obtains its value and whether it has an option spelling.
enum class OptionKind : unsigned char {
  /// Named option taking a value after an equals sign or in the following argument.
  Value,
  /// Boolean switch. A bare spelling supplies true before any polarity adjustment.
  Flag,
  /// Named value emitted once per element by the ordinary sequence emitter.
  RepeatableValue,
  /// Consume an argument by position and use the descriptor name as its help label.
  Positional,
};

/// Fold ASCII capitals without consulting the process locale or modifying other bytes.
[[nodiscard]] constexpr char ascii_lower(const char value) noexcept {
  return value >= 'A' && value <= 'Z' ? static_cast<char>(value - 'A' + 'a') : value;
}

/// Compare an enum identifier with a CLI spelling, ignoring ASCII case, hyphens and
/// underscores. Strip an initial k before a capital in the identifier. If allow_prefix is true,
/// the spelling may end before the identifier.
[[nodiscard]] constexpr bool enum_spelling_matches(std::string_view symbol,
                                                   const std::string_view spelling,
                                                   const bool allow_prefix) noexcept {
  if (symbol.size() > 1U && symbol.front() == 'k' && symbol[1U] >= 'A' && symbol[1U] <= 'Z') {
    symbol.remove_prefix(1U);
  }
  std::size_t symbol_index = 0U;
  std::size_t spelling_index = 0U;
  while (symbol_index < symbol.size() && spelling_index < spelling.size()) {
    while (symbol_index < symbol.size() &&
           (symbol[symbol_index] == '-' || symbol[symbol_index] == '_')) {
      ++symbol_index;
    }
    while (spelling_index < spelling.size() &&
           (spelling[spelling_index] == '-' || spelling[spelling_index] == '_')) {
      ++spelling_index;
    }
    if (symbol_index == symbol.size() || spelling_index == spelling.size())
      break;
    if (ascii_lower(symbol[symbol_index++]) != ascii_lower(spelling[spelling_index++]))
      return false;
  }
  while (symbol_index < symbol.size() &&
         (symbol[symbol_index] == '-' || symbol[symbol_index] == '_'))
    ++symbol_index;
  while (spelling_index < spelling.size() &&
         (spelling[spelling_index] == '-' || spelling[spelling_index] == '_')) {
    ++spelling_index;
  }
  return spelling_index == spelling.size() && (allow_prefix || symbol_index == symbol.size());
}

/// Parse a complete token before applying field limits. Empty optional input clears the value.
/// Booleans accept true, false, 1 and 0. Numbers require full consumption and floating values
/// must be finite. Custom enum spellings match exactly. Otherwise try a normalized full match
/// before a unique prefix.
/// @return The converted value or a ParseError retaining the offending text.
template <class Value>
[[nodiscard]] std::expected<Value, ParseError> parse_scalar(const std::string_view text) {
  if constexpr (OptionalValue<Value>::value) {
    /// Payload parsed recursively for a nonempty optional argument.
    using Inner = typename OptionalValue<Value>::type;
    if (text.empty())
      return Value{};
    auto parsed = parse_scalar<Inner>(text);
    if (!parsed)
      return std::unexpected(std::move(parsed.error()));
    return Value{std::move(*parsed)};
  } else if constexpr (std::is_same_v<Value, std::string>) {
    return std::string(text);
  } else if constexpr (std::is_same_v<Value, std::filesystem::path>) {
    return std::filesystem::path(text);
  } else if constexpr (std::is_same_v<Value, bool>) {
    if (text == "true" || text == "1")
      return true;
    if (text == "false" || text == "0")
      return false;
    return std::unexpected(ParseError{ParseErrorCode::InvalidBoolean, text, "invalid boolean"});
  } else if constexpr (std::is_enum_v<Value>) {
    for (const auto entry : enum_entries<Value>()) {
      if constexpr (requires { cli_enum_spelling(entry.value); }) {
        if (cli_enum_spelling(entry.value) == text)
          return entry.value;
      } else if (enum_spelling_matches(entry.name, text, false)) {
        return entry.value;
      }
    }
    if constexpr (!requires(Value value) { cli_enum_spelling(value); }) {
      std::optional<Value> prefix_match;
      for (const auto entry : enum_entries<Value>()) {
        if (!enum_spelling_matches(entry.name, text, true))
          continue;
        if (prefix_match.has_value()) {
          return std::unexpected(
              ParseError{ParseErrorCode::InvalidValue, text, "ambiguous enum value"});
        }
        prefix_match = entry.value;
      }
      if (prefix_match.has_value())
        return *prefix_match;
    }
    return std::unexpected(ParseError{ParseErrorCode::InvalidValue, text, "invalid enum value"});
  } else if constexpr (std::is_integral_v<Value>) {
    Value value{};
    const auto [position, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || position != text.data() + text.size()) {
      return std::unexpected(ParseError{ParseErrorCode::InvalidInteger, text, "invalid integer"});
    }
    // CLEANUP-IGNORE: Integral and floating parsing report different public error categories and finite-number
    // policy.
    return value;
  } else if constexpr (std::is_floating_point_v<Value>) {
    Value value{};
    const auto [position, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || position != text.data() + text.size() || !std::isfinite(value)) {
      return std::unexpected(
          ParseError{ParseErrorCode::InvalidFiniteNumber, text, "invalid finite number"});
    }
    return value;
  } else {
    static_assert(!sizeof(Value), "static CLI option requires an explicit scalar parser");
  }
}

/// Check numeric bounds and maximum byte lengths on strings and native paths. Empty optionals
/// pass. Minimum byte lengths and aggregate checks belong to full field validation. On failure
/// return InvalidValue with token.
template <class Value>
[[nodiscard]] std::expected<void, ParseError> validate_scalar(const Value& value,
                                                              const FieldConstraint constraint,
                                                              const std::string_view token) {
  if constexpr (OptionalValue<Value>::value) {
    if (value)
      return validate_scalar(*value, constraint, token);
  } else if constexpr (std::is_arithmetic_v<Value> && !std::is_same_v<Value, bool>) {
    if (!satisfies(value, constraint)) {
      return std::unexpected(
          ParseError{ParseErrorCode::InvalidValue, token, "value violates field policy"});
    }
  }
  if constexpr (std::is_same_v<Value, std::string>) {
    if (constraint.maximum_bytes != 0U && value.size() > constraint.maximum_bytes) {
      return std::unexpected(
          ParseError{ParseErrorCode::InvalidValue, token, "value exceeds field policy"});
    }
  }
  if constexpr (std::is_same_v<Value, std::filesystem::path>) {
    if (constraint.maximum_bytes != 0U && value.native().size() > constraint.maximum_bytes) {
      return std::unexpected(
          ParseError{ParseErrorCode::InvalidValue, token, "path exceeds field policy"});
    }
  }
  return {};
}

/// Bind one command argument to a reflected request field. The command owns a static descriptor
/// array in help and emission order. All borrowed strings must remain valid while the
/// descriptor is used.
template <class Request>
struct OptionDescriptor {
  /// Primary spelling used for emission, or the display label of a positional argument.
  std::string_view name;
  /// Optional alternate spelling sharing duplicate detection and presence with the primary
  /// name.
  std::string_view alias;
  /// Optional flag spelling that inverts the parsed boolean.
  std::string_view negated_name;
  /// Help heading printed when the group changes during traversal.
  std::string_view group;
  /// Description printed after the accepted spellings.
  std::string_view help;
  /// Optional null-terminated environment variable name read before parsing arguments.
  std::string_view environment;
  /// Full reflected identity used to detect ownership conflicts and resolve presence queries.
  ReflectedMemberIdentity terminal_member;
  /// Field bounds supplied to assignment after any item policy is merged.
  FieldConstraint constraint{};
  /// Token consumption strategy used during parsing and passed to the emitter.
  OptionKind kind = OptionKind::Value;
  /// Allow multiple explicit occurrences and retain the current positional slot for repeats.
  bool repeatable = false;
  /// Require an explicit occurrence or a successfully assigned nonempty environment value.
  bool required = false;
  /// Apply text, negation and policy to the request. Return a ParseError if assignment fails.
  std::expected<void, ParseError> (*assign)(Request&, std::string_view, bool,
                                            const FieldConstraint);
  /// Append arguments for the current request using the primary and negative spellings, kind
  /// and empty-value setting.
  void (*emit)(std::vector<std::string>&, const Request&, std::string_view, std::string_view,
               OptionKind, bool);
  /// Optional predicate that suppresses emission for a particular request.
  bool (*emission_enabled)(const Request&) noexcept = nullptr;
  /// Apply an already decoded flag, receiving its effective polarity and whether an alias
  /// matched.
  void (*assign_flag)(Request&, bool enabled, bool alias) = nullptr;

  /// Return primary, alternate and negated spellings in lookup order, including empty slots.
  [[nodiscard]] constexpr auto spellings() const noexcept {
    return std::array{name, alias, negated_name};
  }
};

/// Detect sized containers that accept appended elements. Text and filesystem paths remain
/// scalar arguments.
template <class Value>
inline constexpr bool kRepeatableValue =
    !std::is_same_v<Value, std::string> && !std::is_same_v<Value, std::filesystem::path> &&
    requires(Value& value, typename Value::value_type item) {
      value.push_back(std::move(item));
      value.size();
    };
/// Element consumed by one occurrence of a repeatable option.
template <class Value>
using sequence_value_t = typename Value::value_type;

/// Select a scalar for descriptor checks by removing one optional or sequence layer. Return its
/// type identity without constructing a value.
template <class Value>
[[nodiscard]] consteval auto descriptor_scalar_identity() {
  if constexpr (OptionalValue<Value>::value) {
    return std::type_identity<typename OptionalValue<Value>::type>{};
  } else if constexpr (kRepeatableValue<Value>) {
    return std::type_identity<sequence_value_t<Value>>{};
  } else {
    return std::type_identity<Value>{};
  }
}

/// Underlying scalar used for enum and typed flag compatibility checks.
template <class Value>
using descriptor_scalar_t = typename decltype(descriptor_scalar_identity<Value>())::type;

/// Append one owned argument. For enums without a custom CLI spelling, drop an initial k
/// before a capital, lowercase ASCII and insert hyphens at lowercase-to-uppercase transitions.
template <class Value>
void append_scalar(std::vector<std::string>& arguments, const Value& value) {
  if constexpr (std::is_same_v<Value, std::filesystem::path>) {
    arguments.emplace_back(value.string());
  } else if constexpr (std::is_same_v<Value, std::string>) {
    arguments.emplace_back(value);
  } else if constexpr (std::is_enum_v<Value>) {
    if constexpr (requires { cli_enum_spelling(value); }) {
      arguments.emplace_back(cli_enum_spelling(value));
      return;
    }
    std::string_view symbol = enum_name(value);
    if (symbol.size() > 1U && symbol.front() == 'k' && symbol[1U] >= 'A' && symbol[1U] <= 'Z') {
      symbol.remove_prefix(1U);
    }
    std::string spelling;
    spelling.reserve(symbol.size() + 4U);
    for (std::size_t index = 0U; index < symbol.size(); ++index) {
      const char character = symbol[index];
      if (character >= 'A' && character <= 'Z' && index != 0U && symbol[index - 1U] >= 'a' &&
          symbol[index - 1U] <= 'z') {
        spelling.push_back('-');
      }
      spelling.push_back(ascii_lower(character));
    }
    arguments.emplace_back(std::move(spelling));
  } else {
    arguments.emplace_back(std::format("{}", value));
  }
}

/// Assign one occurrence through Access. Negation reverses a boolean. Other values are parsed
/// and checked before assignment or append. Exceeding a declared item limit or inline capacity
/// returns InvalidValue without appending.
template <class Request, auto Access>
[[nodiscard]] std::expected<void, ParseError> assign_accessed(Request& request,
                                                              const std::string_view text,
                                                              const bool negated,
                                                              const FieldConstraint constraint) {
  /// Destination type used to distinguish boolean, scalar and append operations.
  using Value = accessor_value_t<Request, Access>;
  if constexpr (std::is_same_v<Value, bool>) {
    if (text.empty()) {
      access<Request, Access>(request) = !negated;
      return {};
    }
    auto parsed = parse_scalar<bool>(text);
    if (!parsed)
      return std::unexpected(std::move(parsed.error()));
    access<Request, Access>(request) = negated ? !*parsed : *parsed;
    return {};
  } else {
    /// Parse a single element for repeatable fields while retaining optional semantics for
    /// scalar fields.
    using Parsed = typename decltype([] {
      if constexpr (kRepeatableValue<Value>) {
        return std::type_identity<sequence_value_t<Value>>{};
      } else {
        return std::type_identity<Value>{};
      }
    }())::type;
    auto parsed = parse_scalar<Parsed>(text);
    if (!parsed)
      return std::unexpected(std::move(parsed.error()));
    if (auto valid = validate_scalar(*parsed, constraint, text); !valid)
      return std::unexpected(std::move(valid.error()));
    auto& destination = access<Request, Access>(request);
    if constexpr (kRepeatableValue<Value>) {
      if (constraint.maximum_items != 0U && destination.size() >= constraint.maximum_items) {
        return std::unexpected(
            ParseError{ParseErrorCode::InvalidValue, text, "too many option values"});
      }
      if constexpr (IsInplaceVector<Value>::value) {
        if (destination.size() == IsInplaceVector<Value>::capacity) {
          return std::unexpected(
              ParseError{ParseErrorCode::InvalidValue, text, "option capacity exceeded"});
        }
      }
      destination.push_back(std::move(*parsed));
    } else {
      destination = std::move(*parsed);
    }
    return {};
  }
}

/// Append tokens in input order for a sequence and omit absent optionals. Emit a false boolean
/// only when a negated spelling exists. The include_empty switch applies to direct strings and
/// paths.
template <class Request, auto Access>
void emit_accessed(std::vector<std::string>& arguments, const Request& request,
                   const std::string_view name, const std::string_view negated_name,
                   const OptionKind kind, const bool include_empty) {
  /// Underlying type selected through a read-only request for emission.
  using Value = accessor_value_t<const Request, Access>;
  const Value& value = access<const Request, Access>(request);
  if constexpr (std::is_same_v<Value, bool>) {
    if (value) {
      arguments.emplace_back(name);
    } else if (!negated_name.empty()) {
      arguments.emplace_back(negated_name);
    }
  } else if constexpr (OptionalValue<Value>::value) {
    if (!value)
      return;
    if (kind != OptionKind::Positional)
      arguments.emplace_back(name);
    append_scalar(arguments, *value);
  } else if constexpr (kRepeatableValue<Value>) {
    for (const auto& item : value) {
      if (kind != OptionKind::Positional)
        arguments.emplace_back(name);
      append_scalar(arguments, item);
    }
  } else if constexpr (std::is_same_v<Value, std::string>) {
    if (include_empty || !value.empty()) {
      if (kind != OptionKind::Positional)
        arguments.emplace_back(name);
      arguments.emplace_back(value);
    }
  } else if constexpr (std::is_same_v<Value, std::filesystem::path>) {
    if (include_empty || !value.empty()) {
      if (kind != OptionKind::Positional)
        arguments.emplace_back(name);
      arguments.emplace_back(value.string());
    }
  } else if constexpr (std::is_enum_v<Value>) {
    if (kind != OptionKind::Positional)
      arguments.emplace_back(name);
    append_scalar(arguments, value);
  } else {
    if (kind != OptionKind::Positional)
      arguments.emplace_back(name);
    arguments.emplace_back(std::format("{}", value));
  }
}

namespace detail {
/// Bind the full reflected identity, merge the item policy over member constraints and install
/// the assignment and emission callbacks. Fail constant evaluation with invalid_default when
/// the member's default check fails.
template <class Request, auto Access, bool (*EmissionEnabled)(const Request&) noexcept,
          auto Assign = &assign_accessed<Request, Access>,
          auto Emit = &emit_accessed<Request, Access>>
[[nodiscard]] consteval OptionDescriptor<Request> reflected_option(
    std::string_view name, std::string_view help, std::string_view group, std::string_view alias,
    std::string_view negated_name, OptionKind kind, bool repeatable, bool required,
    std::string_view environment, const char* invalid_default, FieldConstraint item_policy = {}) {
  /// Distinguish a direct pointer from a path that exposes its terminal member.
  using AccessType = std::remove_cvref_t<decltype(Access)>;
  if constexpr (std::is_member_object_pointer_v<AccessType>) {
    if (!member_default_satisfies<Access>())
      throw invalid_default;
  } else if constexpr (requires { AccessType::terminal_member; }) {
    if (!member_default_satisfies<AccessType::terminal_member>())
      throw invalid_default;
  }
  return {
    .name = name,
    .alias = alias,
    .negated_name = negated_name,
    .group = group,
    .help = help,
    .environment = environment,
    .terminal_member = accessor_member_identity<Request, Access>(),
    .constraint = merge(accessor_policy<Access>(), item_policy),
    .kind = kind,
    .repeatable = repeatable,
    .required = required,
    .assign = Assign,
    .emit = Emit,
    .emission_enabled = EmissionEnabled,
  };
}

/// Infer flag and repetition behavior from the field. Reject non-boolean negation, invalid
/// sequence limits, empty enums, aliased enum values and empty or duplicate custom enum
/// spellings at compile time.
template <class Request, auto Access, bool (*EmissionEnabled)(const Request&) noexcept = nullptr>
[[nodiscard]] consteval OptionDescriptor<Request> ordinary_option(
    std::string_view name, std::string_view help, std::string_view group, std::string_view alias,
    std::string_view negated_name, bool required, std::string_view environment,
    FieldConstraint item_policy = {}) {
  /// Complete field type that determines token handling and storage capacity.
  using Value = accessor_value_t<Request, Access>;
  /// Element or payload checked for a valid enum vocabulary.
  using Scalar = descriptor_scalar_t<Value>;
  constexpr auto kind =
      std::is_same_v<Value, bool>
          ? OptionKind::Flag
          : (kRepeatableValue<Value> ? OptionKind::RepeatableValue : OptionKind::Value);
  auto descriptor = reflected_option<Request, Access, EmissionEnabled>(
      name, help, group, alias, negated_name, kind, kRepeatableValue<Value>, required, environment,
      "CLI descriptor field default violates its reflected policy", item_policy);
  if constexpr (std::same_as<Value, bool>)
    descriptor.assign_flag = +[](Request& request, bool enabled, bool) {
      access<Request, Access>(request) = enabled;
    };
  if constexpr (std::is_enum_v<Scalar>) {
    constexpr auto entries = enum_entries<Scalar>();
    if (entries.empty())
      throw "CLI enum has no reflected symbols";
    for (std::size_t left = 0U; left < entries.size(); ++left) {
      if constexpr (requires(Scalar value) { cli_enum_spelling(value); }) {
        if (cli_enum_spelling(entries[left].value).empty()) {
          throw "CLI enum contains an empty presentation spelling";
        }
      }
      for (std::size_t right = left + 1U; right < entries.size(); ++right) {
        if (entries[left].value == entries[right].value)
          throw "CLI enum contains aliased values";
        if constexpr (requires(Scalar value) { cli_enum_spelling(value); }) {
          const std::string_view left_spelling = cli_enum_spelling(entries[left].value);
          const std::string_view right_spelling = cli_enum_spelling(entries[right].value);
          if (left_spelling == right_spelling) {
            throw "CLI enum contains duplicate presentation spellings";
          }
        }
      }
    }
  }
  if (!negated_name.empty() && !std::is_same_v<Value, bool>)
    throw "only a boolean option can be negated";
  if (descriptor.constraint.maximum_items != 0U && !descriptor.repeatable) {
    throw "item capacity requires a repeatable option";
  }
  if (!fixed_sequence_capacity_is_valid<Value>(descriptor.constraint.maximum_items)) {
    throw "item policy exceeds fixed-capacity option storage";
  }
  return descriptor;
}
}  // namespace detail

/// Use custom assignment and emission for syntax such as comma-separated lists. CanonicalAccess
/// must identify a member or path supplying identity and constraints. Callbacks must match the
/// descriptor signatures. Specify kind and repeatable explicitly when the syntax differs from a
/// single named value.
template <class Request, auto CanonicalAccess, auto Assign, auto Emit,
          bool (*EmissionEnabled)(const Request&) noexcept = nullptr>
[[nodiscard]] consteval OptionDescriptor<Request> custom_option(
    const std::string_view name, const std::string_view help, const std::string_view group = {},
    const std::string_view alias = {}, const std::string_view negated_name = {},
    const OptionKind kind = OptionKind::Value, const bool repeatable = false,
    const bool required = false, const std::string_view environment = {}) {
  /// Accessor type checked for a direct member pointer or a path with a terminal member.
  using AccessType = std::remove_cvref_t<decltype(CanonicalAccess)>;
  static_assert(
      std::is_member_object_pointer_v<AccessType> || requires { AccessType::terminal_member; },
      "custom CLI option requires a canonical reflected member path");
  static_assert(
      std::is_convertible_v<decltype(Assign), decltype(OptionDescriptor<Request>::assign)>);
  static_assert(std::is_convertible_v<decltype(Emit), decltype(OptionDescriptor<Request>::emit)>);
  return detail::reflected_option<Request, CanonicalAccess, EmissionEnabled, Assign, Emit>(
      name, help, group, alias, negated_name, kind, repeatable, required, environment,
      "custom CLI descriptor field default violates its reflected policy");
}

/// Build an ordinary named option for a request member or path. Access determines the value
/// type and repetition. Negation requires a boolean. The optional EmissionEnabled predicate
/// controls output independently of parsing.
/// @param name Primary command-line spelling.
/// @param help Description shown beside the accepted spellings.
/// @param group Heading for adjacent help entries.
/// @param alias Additional spelling accepted on input.
/// @param negated_name Spelling that reverses boolean polarity.
/// @param required Require a command-line or environment assignment.
/// @param environment Null-terminated variable name, or an empty view to disable environment
/// input.
template <class Request, auto Access, bool (*EmissionEnabled)(const Request&) noexcept = nullptr>
[[nodiscard]] consteval OptionDescriptor<Request> option(
    const std::string_view name, const std::string_view help, const std::string_view group = {},
    const std::string_view alias = {}, const std::string_view negated_name = {},
    const bool required = false, const std::string_view environment = {}) {
  return detail::ordinary_option<Request, Access, EmissionEnabled>(
      name, help, group, alias, negated_name, required, environment);
}

/// Map a nonempty boolean alias to Enabled or Disabled while preserving the primary option's
/// value syntax, emission and presence bit. The mapped values must match the descriptor's
/// scalar type.
template <class Request, auto Access, auto Enabled, decltype(Enabled) Disabled>
[[nodiscard]] consteval OptionDescriptor<Request> option_with_flag_alias(std::string_view name,
                                                                         std::string_view help,
                                                                         std::string_view group,
                                                                         std::string_view alias) {
  static_assert(
      std::is_same_v<descriptor_scalar_t<accessor_value_t<Request, Access>>, decltype(Enabled)>);
  if (alias.empty())
    throw "empty flag alias";
  auto descriptor = option<Request, Access>(name, help, group, alias);
  descriptor.assign_flag = +[](Request& request, bool enabled, bool is_alias) {
    auto& value = access<Request, Access>(request);
    const auto mapped = enabled ? Enabled : Disabled;
    if constexpr (std::same_as<accessor_value_t<Request, Access>, bool>)
      value = is_alias ? mapped : enabled;
    else
      value = mapped;
  };
  return descriptor;
}

/// Expose a boolean through a negative switch. A bare switch clears the member, an explicit
/// false sets it, and emission writes the switch only when the member is false.
template <class Request, auto Access>
[[nodiscard]] consteval OptionDescriptor<Request> negative_flag(const std::string_view name,
                                                                const std::string_view help,
                                                                const std::string_view group = {}) {
  static_assert(std::is_same_v<accessor_value_t<Request, Access>, bool>);
  auto descriptor = option<Request, Access>(name, help, group);
  descriptor.assign_flag = +[](Request& request, bool enabled, bool) {
    access<Request, Access>(request) = !enabled;
  };
  descriptor.assign =
      +[](Request& request, std::string_view text, bool negated, FieldConstraint constraint) {
        return assign_accessed<Request, Access>(request, text, !negated, constraint);
      };
  descriptor.emit = +[](std::vector<std::string>& arguments, const Request& request,
                        std::string_view spelling, std::string_view, OptionKind, bool) {
    if (!access<const Request, Access>(request))
      arguments.emplace_back(spelling);
  };
  return descriptor;
}

// CLEANUP-IGNORE: Item-policy options deliberately extend the ordinary option entry point with one canonical item
// member.
/// Combine a repeatable CLI field's limits with those of CanonicalItemMember. Each stored
/// element must match that member's value type. Both policies come from reflected declarations.
template <class Request, auto Access, auto CanonicalItemMember,
          bool (*EmissionEnabled)(const Request&) noexcept = nullptr>
[[nodiscard]] consteval OptionDescriptor<Request> option_with_item_policy(
    const std::string_view name, const std::string_view help, const std::string_view group = {},
    const std::string_view alias = {}, const std::string_view negated_name = {},
    const bool required = false, const std::string_view environment = {}) {
  /// Collection that receives one element per occurrence.
  using Value = accessor_value_t<Request, Access>;
  static_assert(kRepeatableValue<Value>, "item policy requires a repeatable CLI projection");
  /// Record declaring the member that supplies each item's policy.
  using ItemOwner =
      typename MemberPointerOwner<std::remove_cvref_t<decltype(CanonicalItemMember)>>::type;
  /// Unqualified native field type required of every CLI sequence element.
  using CanonicalItem =
      std::remove_cvref_t<decltype(std::declval<ItemOwner&>().*CanonicalItemMember)>;
  static_assert(std::is_same_v<sequence_value_t<Value>, CanonicalItem>,
                "CLI projection item must match its canonical reflected member");
  return detail::ordinary_option<Request, Access, EmissionEnabled>(
      name, help, group, alias, negated_name, required, environment,
      policy_of_member<CanonicalItemMember>());
}

/// Bind by order among positional descriptors, using name as a help label. A repeatable
/// positional keeps consuming subsequent positional arguments.
template <class Request, auto Access, bool (*EmissionEnabled)(const Request&) noexcept = nullptr>
[[nodiscard]] consteval OptionDescriptor<Request> positional(const std::string_view name,
                                                             const std::string_view help,
                                                             const bool required = false) {
  auto descriptor =
      option<Request, Access, EmissionEnabled>(name, help, "Positionals", {}, {}, required);
  descriptor.kind = OptionKind::Positional;
  return descriptor;
}

/// Locate the sole descriptor with the given full member identity. A missing or ambiguous match
/// fails constant evaluation.
template <class Request, std::size_t Count>
[[nodiscard]] consteval std::size_t unique_descriptor_index(
    const std::array<OptionDescriptor<Request>, Count>& descriptors,
    const ReflectedMemberIdentity identity) {
  std::size_t result = Count;
  for (std::size_t index = 0U; index < Count; ++index) {
    if (descriptors[index].terminal_member != identity)
      continue;
    if (result != Count)
      throw "multiple descriptors have the requested reflected identity";
    result = index;
  }
  if (result == Count)
    throw "no descriptor has the requested reflected identity";
  return result;
}

/// Keep the populated request together with explicit command-line presence so callers can
/// distinguish omitted values from explicitly supplied defaults.
template <class Request>
struct ParsedCommand {
  /// Owned result after applying environment values and command-line assignments.
  Request request;
  /// Bits indexed by the original descriptor order, excluding environment-only assignments.
  PresenceSet presence;
  /// Descriptor position resolved at compile time from the request and access path.
  template <const auto& Options, auto Access>
  static constexpr std::size_t ordinal =
      unique_descriptor_index(Options, accessor_member_identity<Request, Access>());

  /// Check whether any accepted spelling was supplied explicitly. Use the same Options array
  /// that parsed the command.
  template <const auto& Options, auto Access>
  [[nodiscard]] constexpr bool supplied() const noexcept {
    return presence.test(ordinal<Options, Access>);
  }
};

/// Apply nonempty environment values before explicit arguments. An invalid environment value
/// fails immediately. Ordinary scalar options replace earlier environment values and repeated
/// options append. A standalone double hyphen switches to positional parsing.
/// @param arguments Tokens for the selected command, excluding the command name.
/// @param descriptors Command descriptors in positional and presence order, within the fixed
/// capacity.
/// @return The populated request and explicit presence bits, or the first parse error.
template <class Request>
[[nodiscard]] std::expected<ParsedCommand<Request>, ParseError> parse(
    const std::span<const std::string_view> arguments,
    const std::span<const OptionDescriptor<Request>> descriptors) {
  if (descriptors.size() > kMaximumCommandOptions) {
    return std::unexpected(
        ParseError{ParseErrorCode::InvalidValue, {}, "command descriptor capacity exceeded"});
  }
  ParsedCommand<Request> result{};
  PresenceSet environment_presence;
  for (std::size_t descriptor_index = 0U; descriptor_index < descriptors.size();
       ++descriptor_index) {
    const auto& descriptor = descriptors[descriptor_index];
    if (descriptor.environment.empty())
      continue;
    if (const char* value = std::getenv(descriptor.environment.data());
        value != nullptr && value[0] != '\0') {
      if (auto assigned = descriptor.assign(result.request, value, false, descriptor.constraint);
          !assigned) {
        return std::unexpected(std::move(assigned.error()));
      }
      environment_presence.set(descriptor_index);
    }
  }
  bool positional_only = false;
  std::size_t positional_index = 0U;
  for (std::size_t index = 0U; index < arguments.size(); ++index) {
    const std::string_view token = arguments[index];
    if (token == "--") {
      positional_only = true;
      continue;
    }
    std::string_view spelling = token;
    std::string_view inline_value;
    const std::size_t equals = positional_only ? std::string_view::npos : token.find('=');
    const bool has_inline_value = equals != std::string_view::npos;
    if (has_inline_value) {
      spelling = token.substr(0U, equals);
      inline_value = token.substr(equals + 1U);
    }
    const OptionDescriptor<Request>* descriptor = nullptr;
    std::size_t descriptor_index = 0U;
    bool negated = false;
    if (!positional_only) {
      for (; descriptor_index < descriptors.size(); ++descriptor_index) {
        const auto& candidate = descriptors[descriptor_index];
        if (candidate.kind == OptionKind::Positional)
          continue;
        for (const auto name : candidate.spellings()) {
          if (name.empty() || spelling != name)
            continue;
          descriptor = &candidate;
          negated = name == candidate.negated_name;
          break;
        }
        if (descriptor)
          break;
      }
    }
    if (descriptor == nullptr && (positional_only || !spelling.starts_with('-'))) {
      std::size_t ordinal = 0U;
      for (descriptor_index = 0U; descriptor_index < descriptors.size(); ++descriptor_index) {
        const auto& candidate = descriptors[descriptor_index];
        if (candidate.kind != OptionKind::Positional)
          continue;
        if (ordinal++ < positional_index)
          continue;
        descriptor = &candidate;
        if (!candidate.repeatable)
          ++positional_index;
        break;
      }
    }
    if (descriptor == nullptr) {
      return std::unexpected(ParseError{ParseErrorCode::UnknownOption, spelling, "unknown option"});
    }
    if (result.presence.test(descriptor_index) && !descriptor->repeatable) {
      return std::unexpected(
          ParseError{ParseErrorCode::DuplicateOption, spelling, "duplicate option"});
    }
    std::string_view value = descriptor->kind == OptionKind::Positional ? token : inline_value;
    const bool flag_alias =
        descriptor->assign_flag && !descriptor->alias.empty() && spelling == descriptor->alias;
    if (descriptor->kind == OptionKind::Flag || flag_alias) {
      auto flag = parse_scalar<bool>(has_inline_value ? value : "true");
      if (!flag)
        return std::unexpected(std::move(flag.error()));
      if (descriptor->assign_flag) {
        descriptor->assign_flag(result.request, *flag != negated, flag_alias);
        result.presence.set(descriptor_index);
        continue;
      }
      // Custom flag syntax still receives its original text and polarity.
    } else if (descriptor->kind != OptionKind::Positional && !has_inline_value) {
      if (++index == arguments.size() || arguments[index] == "--") {
        return std::unexpected(
            ParseError{ParseErrorCode::MissingValue, spelling, "missing option value"});
      }
      value = arguments[index];
    }
    if (auto assigned = descriptor->assign(result.request, value, negated, descriptor->constraint);
        !assigned) {
      const ParseError& error = assigned.error();
      return std::unexpected(
          ParseError{error.code, spelling, std::format("{}: {}", spelling, error.what())});
    }
    result.presence.set(descriptor_index);
  }
  for (std::size_t index = 0U; index < descriptors.size(); ++index) {
    if (descriptors[index].required && !result.presence.test(index) &&
        !environment_presence.test(index)) {
      return std::unexpected(ParseError{ParseErrorCode::MissingRequired, descriptors[index].name,
                                        "required option is missing"});
    }
  }
  return result;
}

/// Parse against a fixed descriptor array and return the request with presence information.
/// @throws ParseError if an argument, environment assignment or required-option check fails.
template <class Request, std::size_t Count>
[[nodiscard]] ParsedCommand<Request> parse_or_throw(
    std::span<const std::string_view> arguments,
    const std::array<OptionDescriptor<Request>, Count>& descriptors) {
  auto parsed = parse<Request>(arguments, descriptors);
  if (!parsed)
    throw std::move(parsed.error());
  return std::move(*parsed);
}

/// Append enabled descriptors in order. Insert a single double hyphen before the first enabled
/// positional emitter, even if it produces no tokens. Place named options before positionals
/// when the result will be parsed again.
/// @param arguments Destination vector whose existing entries are retained.
/// @param request Source of values and emission conditions.
/// @param descriptors Ordered command descriptors.
/// @param include_empty Forward the empty-value setting to each emitter.
template <class Request>
void emit(std::vector<std::string>& arguments, const Request& request,
          const std::span<const OptionDescriptor<Request>> descriptors,
          const bool include_empty = false) {
  bool positional_separator_emitted = false;
  for (const auto& descriptor : descriptors) {
    if (descriptor.emit == nullptr ||
        (descriptor.emission_enabled != nullptr && !descriptor.emission_enabled(request))) {
      continue;
    }
    if (descriptor.kind == OptionKind::Positional && !positional_separator_emitted) {
      arguments.emplace_back("--");
      positional_separator_emitted = true;
    }
    descriptor.emit(arguments, request, descriptor.name, descriptor.negated_name, descriptor.kind,
                    include_empty);
  }
}

/// Append a fixed command table's output using the same separator and empty-value rules as the
/// descriptor span overload.
template <class Request, std::size_t Count>
void emit(std::vector<std::string>& arguments, const Request& request,
          const std::array<OptionDescriptor<Request>, Count>& descriptors,
          const bool include_empty = false) {
  emit(arguments, request, std::span<const OptionDescriptor<Request>>{descriptors}, include_empty);
}

/// Build help text from the description, usage line and ordered descriptors. Emit headings on
/// group changes and list all nonempty spellings beside their help text.
template <class Request>
[[nodiscard]] std::string help(const std::string_view usage, const std::string_view description,
                               const std::span<const OptionDescriptor<Request>> descriptors) {
  std::string result(description);
  result += "\nUsage: ";
  result += usage;
  std::string_view previous_group;
  for (const OptionDescriptor<Request>& descriptor : descriptors) {
    if (descriptor.group != previous_group) {
      result += "\n";
      result += descriptor.group.empty() ? "Options:" : descriptor.group;
      previous_group = descriptor.group;
    }
    result += "\n  ";
    for (const auto spelling : descriptor.spellings()) {
      if (spelling.empty())
        continue;
      if (spelling != descriptor.name)
        result += ", ";
      result += spelling;
    }
    result += "  ";
    result += descriptor.help;
  }
  return result;
}

/// Render a fixed descriptor array in declaration order using the same grouping rules as the
/// span overload.
template <class Request, std::size_t Count>
[[nodiscard]] std::string help(const std::string_view usage, const std::string_view description,
                               const std::array<OptionDescriptor<Request>, Count>& descriptors) {
  return help<Request>(usage, description, std::span<const OptionDescriptor<Request>>{descriptors});
}

/// Record the ownership decision for a constrained field omitted from a command.
struct UnexposedMember {
  /// Full member path checked against both options and other exclusions.
  ReflectedMemberIdentity identity;
  /// Borrowed explanation of which boundary supplies or manages the value.
  std::string_view reason;
};

/// Derive an exclusion from the same accessor used for an option. An empty reason fails
/// constant evaluation.
template <class Request, auto Access>
[[nodiscard]] consteval UnexposedMember unexposed(const std::string_view reason) {
  if (reason.empty())
    throw "unexposed CLI member requires an ownership reason";
  return {accessor_member_identity<Request, Access>(), reason};
}

namespace detail {
/// Require an exposure decision for numeric bounds, finiteness, maximum bytes or maximum items.
/// A minimum byte bound alone does not trigger the audit.
[[nodiscard]] consteval bool has_cli_policy(const FieldConstraint policy) noexcept {
  return policy.has_minimum || policy.has_maximum || policy.finite || policy.maximum_bytes != 0U ||
         policy.maximum_items != 0U;
}

/// Descend into ordinary aggregate records, treating text, paths, opaque storage and types with
/// a value_type as leaves.
template <class Value>
inline constexpr bool kReflectedCliAggregate =
    std::is_class_v<Value> && std::is_aggregate_v<Value> && !std::is_same_v<Value, std::string> &&
    !std::is_same_v<Value, std::filesystem::path> && !kOpaqueRelationStorage<Value> &&
    !requires { typename Value::value_type; };

/// Visit policy-bearing identities through bases and nested aggregates. Inheritance preserves
/// the current prefix and descending into a member extends it.
template <class Root, class Current, auto... Prefix, class Visitor>
consteval void visit_cli_policy_members(Visitor& visitor) {
  visit_materialized_bases<Current>(
      [&]<class Base>() { visit_cli_policy_members<Root, Base, Prefix...>(visitor); });
  visit_materialized_members<Current>([&]<class Declaration>(const auto&) {
    if constexpr (requires { Declaration::pointer; }) {
      constexpr auto pointer = Declaration::pointer;
      constexpr FieldConstraint policy = policy_of_member<pointer>();
      /// Unwrapped field type checked for further aggregate traversal.
      using Member = OptionalValueT<decltype(std::declval<Current&>().*pointer)>;
      if constexpr (has_cli_policy(policy)) {
        visitor(ReflectedMemberIdentity::from_path<Root, Prefix..., pointer>());
      }
      if constexpr (kReflectedCliAggregate<Member>) {
        visit_cli_policy_members<Root, Member, Prefix..., pointer>(visitor);
      }
    }
  });
}
}  // namespace detail

/// Check capacity, required callbacks, primary names, spelling uniqueness, positional aliases
/// and numeric bound order at compile time. Every audited field must have exactly one
/// descriptor or justified exclusion. Invalid, overlapping or unmatched exclusions fail the
/// audit.
template <class Request, std::size_t Count, std::size_t ExcludedCount>
consteval void audit_descriptors(const std::array<OptionDescriptor<Request>, Count>& descriptors,
                                 const std::array<UnexposedMember, ExcludedCount>& excluded) {
  static_assert(Count <= kMaximumCommandOptions, "command exceeds fixed presence capacity");
  for (std::size_t left = 0U; left < Count; ++left) {
    if (descriptors[left].name.empty() || descriptors[left].assign == nullptr ||
        descriptors[left].emit == nullptr) {
      throw "invalid command descriptor";
    }
    if (!descriptors[left].terminal_member.valid()) {
      throw "command descriptor has no reflected terminal identity";
    }
    const auto names = descriptors[left].spellings();
    for (std::size_t index = 1U; index < names.size(); ++index) {
      if (names[index].empty())
        continue;
      for (std::size_t prior = 0U; prior < index; ++prior)
        if (names[index] == names[prior])
          throw "duplicate spelling within command descriptor";
    }
    if (descriptors[left].kind == OptionKind::Positional && !descriptors[left].alias.empty()) {
      throw "positional descriptor cannot have an alias";
    }
    if (descriptors[left].constraint.has_minimum && descriptors[left].constraint.has_maximum &&
        descriptors[left].constraint.minimum > descriptors[left].constraint.maximum) {
      throw "invalid command field policy";
    }
    for (std::size_t right = left + 1U; right < Count; ++right) {
      if (descriptors[left].terminal_member == descriptors[right].terminal_member) {
        throw "multiple CLI descriptors own the same reflected member path";
      }
      const auto other = descriptors[right].spellings();
      for (const auto name : names) {
        if (name.empty())
          continue;
        for (const auto candidate : other)
          if (name == candidate)
            throw "duplicate command spelling";
      }
    }
  }
  std::array<bool, ExcludedCount> matched_exclusions{};
  for (std::size_t left = 0U; left < ExcludedCount; ++left) {
    if (!excluded[left].identity.valid() || excluded[left].reason.empty()) {
      throw "invalid unexposed CLI member decision";
    }
    for (const auto& descriptor : descriptors) {
      if (descriptor.terminal_member == excluded[left].identity) {
        throw "CLI member cannot be both exposed and unexposed";
      }
    }
    for (std::size_t right = left + 1U; right < ExcludedCount; ++right) {
      if (excluded[left].identity == excluded[right].identity) {
        throw "duplicate unexposed CLI member decision";
      }
    }
  }
  auto verify_ownership = [&](const ReflectedMemberIdentity identity) consteval {
    std::size_t owners = 0U;
    for (const auto& descriptor : descriptors)
      owners += descriptor.terminal_member == identity ? 1U : 0U;
    for (std::size_t index = 0U; index < ExcludedCount; ++index) {
      if (excluded[index].identity == identity) {
        ++owners;
        matched_exclusions[index] = true;
      }
    }
    if (owners != 1U)
      throw "policy-bearing CLI member lacks one exposure decision";
  };
  detail::visit_cli_policy_members<Request, Request>(verify_ownership);
  for (const bool matched : matched_exclusions) {
    if (!matched)
      throw "unexposed CLI member decision does not name a policy-bearing member";
  }
}

/// Audit a command with no exclusions. Every member selected by the CLI policy traversal must
/// have a descriptor.
template <class Request, std::size_t Count>
consteval void audit_descriptors(const std::array<OptionDescriptor<Request>, Count>& descriptors) {
  audit_descriptors(descriptors, std::array<UnexposedMember, 0U>{});
}
}  // namespace mmltk::frameworks::reflection
