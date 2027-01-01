#pragma once
#include <algorithm>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <iomanip>
#include <meta>
#include <optional>
#include <ostream>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <variant>
#include "binding_writer.h"
#include "controller/browser/schema/application_schema.h"
#include "value_emitter.h"
#include "controller/browser/schema/value_schema.h"
#include "controller/browser/client_record.h"
#include "controller/contracts/integration_control.h"
#include "controller/contracts/integration_scenarios.h"
#include "controller/contracts/settings/settings_projection.h"
#include "controller/contracts/workspace/workspace_input.h"
#include "frameworks/reflection/field_policy.h"
#include "frameworks/reflection/record_projection.h"
#include "frameworks/reflection/reflected_field_policy.h"
#include "frameworks/reflection/reflection_metadata.h"
#include "frameworks/serialization/cbor_wire.h"
#include "frameworks/serialization/reflected_cbor.h"

namespace mmltk::controller::browser {
/// Generate record envelopes, payload decoding and bounds for the Rust browser protocol.
namespace record_emission {
/// Classify native record shapes during protocol projection.
namespace schema = application_schema_detail;
/// Discover member identities and field limits from their declarations.
namespace reflect = frameworks::reflection;
/// Use the native serialization vocabulary to determine record and envelope encodings.
namespace cbor = frameworks::serialization;

/// Detect dynamic wire values recursively inside optionals, sequences and reflected objects.
template <class Field>
[[nodiscard]] consteval bool has_dynamic_payload() {
  /// Payload type after looking through optional presence.
  using T = reflect::OptionalValueT<Field>;
  if constexpr (std::same_as<T, wire::Value>)
    return true;
  else if constexpr (schema::Sequence<T>::value)
    return has_dynamic_payload<typename T::value_type>();
  else if constexpr (schema::ReflectedObject<T>) {
    bool dynamic = false;
    reflect::visit_record_fields<T>([&]<class Member>(const auto&) {
      dynamic |= has_dynamic_payload<typename Member::member_type>();
    });
    return dynamic;
  } else
    return false;
}

/// Shared wire spelling of the protocol version field derived from the intent declaration.
inline constexpr auto protocol_name =
    reflect::materialized_member_name<&Intent::protocol_version>();

/// Generate a consumed-field struct and splitter that verifies version and required slots while
/// preserving optional absence.
template <class Record>
void emit_payload_split(ApplicationBindingWriter& writer) {
  constexpr bool versioned = requires { &Record::protocol_version; };
  const auto name = rust_type<Record>() + "Fields";
  const auto source = native_source<Record>();
  writer.define("module", name, source + " consumed fields");
  writer.define("impl " + name, "split", source);
  auto& output = writer.output();
  output << "pub(crate) struct " << name << " {\n";
  ApplicationBindingSection checks, fields;
  std::size_t index = 0U;
  reflect::visit_record_fields<Record>([&]<class Member>(const auto& fact) {
    const auto slot = "__slot" + std::to_string(index++);
    if (fact.member_name == protocol_name) {
      checks << "check_record_version(" << slot << ".as_ref())?;\n";
      return;
    }
    const auto field = rust_identifier(fact.member_name, false);
    writer.define("struct " + name, field, source + "." + std::string(fact.member_name));
    constexpr bool optional = schema::Optional<typename Member::member_type>::value;
    output << "pub " << field << ": " << (optional ? "Option<Value>" : "Value") << ",\n";
    fields << field << ": " << slot << (optional ? "" : ".ok_or(missing)?") << ",\n";
  });
  output
      << "}\nimpl " << name
      << " { pub(crate) fn split(value: Value, missing: &'static str) -> Result<Self, String> {\n"
      << "if value.object().is_none() { return Err(\""
      << (versioned ? "protocol version mismatch" : "record payload must be an object")
      << "\".into()) }\n";
  emit_named_field_split<Record>(output);
  output
      << checks.view()
      << "if let Some(name) = __unknown { return Err(format!(\"unknown record field {name}\")) }\n"
      << "Ok(Self {\n"
      << fields.view() << "}) } }\n";
}

/// Accumulate Rust match arms for bounded decoding of fixed and dynamic server record paths.
class RecordPaths final {
  /// Shared registry for reserving each distinct record path.
  ApplicationBindingWriter& writer_;
  /// Enum cases representing record and collection positions.
  ApplicationBindingSection variants_;
  /// Match arms limiting the item count at each collection.
  ApplicationBindingSection counts_;
  /// Limits on encoded map key length by path.
  ApplicationBindingSection keys_;
  /// Transitions from array positions to their element path.
  ApplicationBindingSection arrays_;
  /// Transitions from record keys to child paths.
  ApplicationBindingSection maps_;
  /// Maximum permitted scalar byte lengths by path.
  ApplicationBindingSection leaves_;

  /// Emit a child path with its reflected constraints. Require explicit dynamic bounds and positive
  /// collection capacities.
  template <class T, class Declaration>
  void Child(std::ostream& output, const std::string& path, bool fallback) {
    /// Underlying payload shape independent of optional field presence.
    using Type = reflect::OptionalValueT<T>;
    constexpr auto constraint = reflect::policy_of_member<Declaration::pointer>();
    if constexpr (std::same_as<Type, wire::Value>) {
      static_assert(constraint.maximum_bytes && constraint.maximum_items,
                    "dynamic record payload requires byte and item limits");
      output << "Self::Dynamic { maximum_bytes: " << constraint.maximum_bytes
             << ", maximum_items: " << constraint.maximum_items << " }";
    } else if constexpr (schema::Sequence<Type>::value) {
      static_assert(!schema::ByteSequence<Type>::value, "unsupported server record byte sequence");
      constexpr auto count = schema::Sequence<Type>::bounded ? schema::Sequence<Type>::extent
                                                             : constraint.maximum_items;
      static_assert(count > 0U, "record collection requires a positive count limit");
      writer_.define("enum ReflectedRecordPath", path, native_source<Declaration>());
      variants_ << path << ",\n";
      counts_ << "Self::" << path << " => " << count << ",\n";
      ApplicationBindingSection child;
      Child<typename Type::value_type, Declaration>(child, path + "Item", fallback);
      arrays_ << "Self::" << path << " => " << child.view() << ",\n";
      output << "Self::" << path;
    } else if constexpr (schema::ReflectedObject<Type>) {
      output << "Self::" << Visit<Type>(fallback);
    } else if constexpr (std::is_enum_v<Type> || std::same_as<Type, std::string> ||
                         std::same_as<Type, std::filesystem::path>) {
      std::size_t bound = constraint.maximum_bytes;
      if constexpr (std::is_enum_v<Type>) {
        for (auto entry : reflect::enum_entries<Type>())
          bound = std::max(bound, entry.name.size());
      } else
        static_assert(constraint.maximum_bytes > 0U, "record text requires a positive byte limit");
      if (fallback) {
        output << "Self::FallbackLeaf { maximum_bytes: " << bound << ", maximum_key_bytes: "
               << (std::is_enum_v<Type> ? "MAX_INTENT_VALUE_BYTES" : std::to_string(bound)) << " }";
      } else
        output << "Self::Leaf { maximum_bytes: " << bound << " }";
    } else {
      static_assert(std::is_arithmetic_v<Type>, "unsupported server-record preflight shape");
      // Dynamic envelope owners report scalar type errors during conversion.
      output << (fallback ? "Self::Fallback" : "Self::Leaf { maximum_bytes: 0 }");
    }
  }

public:
  /// Retain the binding writer while traversing all server payloads.
  explicit RecordPaths(ApplicationBindingWriter& writer) : writer_(writer) {}

  /// Discover a record path once per decoding policy, distinguishing strict shapes from conversion
  /// fallback within a dynamic envelope.
  template <class Record>
  [[nodiscard]] std::string Visit(bool inherited_fallback = false) {
    static_assert(schema::ReflectedObject<Record>);
    // A fixed object may occur both in a fixed record and under a dynamic
    // envelope. Only the latter defers malformed shapes to typed conversion.
    constexpr bool dynamic = has_dynamic_payload<Record>();
    const bool fallback = dynamic || inherited_fallback;
    const auto name = rust_type<Record>() + (inherited_fallback && !dynamic ? "WithFallback" : "");
    if (!writer_.reserve("enum ReflectedRecordPath", name, native_source<Record>()))
      return name;
    if constexpr (dynamic)
      emit_payload_split<Record>(writer_);
    variants_ << name << ",\n";
    counts_ << "Self::" << name << " => " << reflect::record_field_count<Record>() << ",\n";
    std::size_t key_bytes = 0U;
    ApplicationBindingSection members;
    reflect::visit_record_fields<Record>([&]<class Declaration>(const auto& fact) {
      key_bytes = std::max(key_bytes, fact.member_name.size());
      members << "b" << std::quoted(fact.member_name) << " => ";
      Child<typename Declaration::member_type, Declaration>(
          members, name + rust_identifier(fact.member_name, true), fallback);
      members << ",\n";
    });
    if (!fallback) {
      keys_ << "Self::" << name << " => " << key_bytes << ",\n";
      leaves_ << "Self::" << name << " => 0,\n";
    }
    maps_ << "Self::" << name << " => match key {\n"
          << members.view() << "_ => "
          << (fallback ? "Self::Fallback" : "Self::Leaf { maximum_bytes: 0 }") << ", },\n";
    return name;
  }

  /// Write the path enum and direct limit and traversal methods from the accumulated cases.
  void Emit() {
    writer_.define("module", "ReflectedRecordPath", "canonical server record preflight");
    for (const auto name : {"Envelope", "Fallback", "FallbackLeaf", "Dynamic", "Leaf"})
      writer_.define("enum ReflectedRecordPath", name, "protocol path");
    writer_.output()
        << "#[derive(Clone, Copy)]\npub enum ReflectedRecordPath {\n"
        << variants_.view()
        << "Envelope(Option<ServerRecordKind>), Fallback, FallbackLeaf { maximum_bytes: usize, "
           "maximum_key_bytes: usize },\n"
           "Leaf { maximum_bytes: usize }, Dynamic { maximum_bytes: usize, maximum_items: usize } "
           "}\n"
           "impl ReflectedRecordPath {\npub fn max_collection_items(self) -> usize { match self {\n"
        << counts_.view() << "Self::Envelope(_) => " << wire::VariantEnvelope::field_count
        << ", Self::Fallback | Self::FallbackLeaf { .. } => MAX_INTENT_VALUE_ITEMS,\n"
           "Self::Leaf { .. } => 0, Self::Dynamic { maximum_items, .. } => maximum_items, } }\n"
           "pub fn max_leaf_bytes(self) -> usize { match self {\n"
        << leaves_.view()
        << "Self::Leaf { maximum_bytes } | Self::FallbackLeaf { maximum_bytes, .. } | "
           "Self::Dynamic { maximum_bytes, .. } => maximum_bytes, _ => MAX_INTENT_VALUE_BYTES, } "
           "}\n"
           "pub fn max_key_bytes(self) -> usize { match self {\n"
        << keys_.view()
        << "Self::Leaf { .. } => 0, Self::FallbackLeaf { maximum_key_bytes, .. } => "
           "maximum_key_bytes, _ => self.max_leaf_bytes(), } }\n"
           "pub fn array_child(self) -> Self { match self {\n"
        << arrays_.view()
        << "Self::Dynamic { .. } => self, _ => Self::Fallback, } }\n"
           "pub fn map_child(self, key: &[u8]) -> Self { match self {\n"
        << maps_.view() << "Self::Envelope(Some(kind)) if key == b"
        << std::quoted(wire::VariantEnvelope::payload_key)
        << " => kind.reflected_preflight(), Self::Dynamic { .. } => self, _ => Self::Fallback, } } "
           "}\n";
  }
};

/// Generate server envelope routing, version checks and payload splits alongside bounded decoding
/// paths.
template <class EmitType>
void emit_server_records(ApplicationBindingWriter& writer, EmitType&& emit_type) {
  auto& output = writer.output();
  writer.define("module", "check_record_version", "server protocol admission");
  writer.define("module", "check_payload_version", "fixed record protocol admission");
  output << "fn check_record_version(value: Option<&Value>) -> Result<(), String> {\n"
            "if value.and_then(Value::integer_u64) == Some(BROWSER_PROTOCOL_VERSION) { Ok(()) } "
            "else { Err(\"protocol version mismatch\".into()) } }\n"
            "pub(crate) fn check_payload_version(payload: &Value) -> Result<(), String> { "
            "check_record_version(payload.field("
         << std::quoted(protocol_name) << ")) }\n";
  RecordPaths paths(writer);
  ApplicationBindingSection alternatives, names, parsers, roots, all;
  schema::Variant<ServerRecord>::Visit([&]<class Alternative>() {
    /// Native envelope association identifying a server payload's wire kind.
    using Envelope = cbor::ReflectedVariantEnvelope<ServerRecord, Alternative>;
    static_assert(Envelope::kind.size() <= 23U,
                  "native server-record kind exceeds the protocol preflight discriminator bound");
    static_assert(reflect::materialized_member_name<&Alternative::protocol_version>() ==
                  protocol_name);
    const auto variant = rust_identifier(Envelope::kind, true);
    writer.define("enum ServerRecordKind", variant,
                  "native server record " + std::string(Envelope::kind));
    alternatives << variant << ",\n";
    all << "Self::" << variant << ", ";
    names << "Self::" << variant << " => " << std::quoted(Envelope::kind) << ",\n";
    parsers << "b" << std::quoted(Envelope::kind) << " => Some(Self::" << variant << "),\n";
    if constexpr (!has_dynamic_payload<Alternative>())
      emit_type.template operator()<Alternative>();
    roots << "Self::" << variant << " => ReflectedRecordPath::" << paths.Visit<Alternative>()
          << ",\n";
  });
  writer.define("module", "ServerRecordKind", "canonical server record discriminator");
  output << "#[derive(Debug, Clone, Copy, PartialEq, Eq)]\npub enum ServerRecordKind {\n"
         << alternatives.view() << "}\nimpl ServerRecordKind {\npub const ALL: [Self; "
         << std::variant_size_v<ServerRecord> << "] = [" << all.view()
         << "];\npub fn parse(kind: &[u8]) -> Option<Self> { match kind {\n"
         << parsers.view()
         << "_ => None, } }\npub fn wire_name(self) -> &'static str { match self {\n"
         << names.view()
         << "} }\npub fn reflected_preflight(self) -> ReflectedRecordPath { match self {\n"
         << roots.view() << "} } }\n";
  paths.Emit();
}

/// Project a client record with native field spellings or reuse an existing shared control type.
template <class Record>
void emit_client_record(ApplicationBindingWriter& writer) {
  constexpr bool shared = [] consteval {
    bool found = false;
    schema::Variant<ServerRecord>::Visit([&]<class T>() { found |= std::same_as<T, Record>; });
    return found;
  }();
  constexpr bool root = requires { &Record::protocol_version; };
  const auto name = rust_type<Record>();
  const auto source = native_source<Record>();
  auto& output = writer.output();
  if constexpr (!shared) {
    writer.define("module", name, source);
    output << "#[derive(Debug, Clone, PartialEq)]\npub struct " << name << " {\n";
    ApplicationBindingSection members;
    std::size_t slot{};
    reflect::visit_record_fields<Record>([&]<class Field>(const auto& fact) {
      const auto index = slot++;
      if (fact.member_name == protocol_name)
        return;
      const std::string member(fact.member_name);
      writer.define("struct " + name, member, source + "." + member);
      output << "pub " << member << ": " << rust_type<typename Field::member_type>() << ",\n";
      members << member << ": FromApplicationValue::from_application_value(__slot" << index
              << ".ok_or(\"missing field " << member << "\")?)?,\n";
    });
    output << "}\n";
    if constexpr (!std::same_as<Record, Interaction>) {
      writer.define("impl " + name, "from_application_value", source);
      output << "#[cfg(test)]\nimpl FromApplicationValue for " << name
             << " { fn from_application_value(value: Value) -> Result<Self, String> {\n";
      if constexpr (root)
        output << "check_payload_version(&value)?;\n";
      emit_named_field_split<Record>(output);
      output
          << "if __unknown.is_some() { return Err(\"unknown object field\".into()) }\nOk(Self {\n"
          << members.view() << "}) } }\n";
    }
  }
  output << "impl " << name << " {\n";
  if constexpr (root) {
    /// Resolve the wire discriminator for this client record from its variant alternative.
    using Envelope = cbor::ReflectedVariantEnvelope<ClientRecord, Record>;
    static_assert(reflect::materialized_member_name<&Record::protocol_version>() == protocol_name);
    writer.define("impl " + name, "CLIENT_KIND", source);
    output << "pub(crate) const CLIENT_KIND: &'static str = " << std::quoted(Envelope::kind)
           << ";\n";
  }
  writer.define("impl " + name, "client_value", source + " borrowed client projection");
  output << "pub(crate) fn client_value(&self) -> Value { Value::Object(vec![\n";
  reflect::visit_record_fields<Record>([&]<class Field>(const auto& fact) {
    /// Native member type used to choose scalar or sequence conversion in the borrowed client
    /// value.
    using Type = typename Field::member_type;
    const auto member =
        shared ? rust_identifier(fact.member_name, false) : std::string(fact.member_name);
    output << "(" << std::quoted(fact.member_name) << ".into(), ";
    if (!shared && fact.member_name == protocol_name)
      output << "BROWSER_PROTOCOL_VERSION.into_application_value()";
    else if constexpr (schema::Sequence<Type>::value && !schema::ByteSequence<Type>::value)
      output << "Value::Array(self." << member << ".iter().map("
             << rust_type<typename Type::value_type>() << "::client_value).collect())";
    else
      output << "self." << member << ".clone().into_application_value()";
    output << "),\n";
  });
  output << "]) } }\n";
}

/// Generate outgoing protocol records and request the compact encoders required by the composition.
template <class Composition>
void emit_client_records(ApplicationBindingWriter& writer, auto emit_compact_type) {
  ApplicationBindingSection endpoints, opcodes;
  std::size_t count{};
  visit_interaction_opcodes<Composition>([&]<class Endpoint>(const auto opcode) {
    emit_compact_type.template operator()<typename Endpoint::request_type>();
    endpoints << opcode << " => Some(" << Endpoint::stable_id << "),\n";
    opcodes << Endpoint::stable_id << " => Some(" << opcode << "),\n";
    ++count;
  });
  emit_client_record<IntentField>(writer);
  writer.define("module", "ClientRecord", "canonical client record");
  writer.define("impl ClientRecord", "from_named", "named client record dispatch");
  ApplicationBindingSection alternatives, parsers;
  schema::Variant<ClientRecord>::Visit([&]<class Record>() {
    emit_client_record<Record>(writer);
    const auto name = rust_type<Record>();
    const auto variant =
        rust_identifier(cbor::ReflectedVariantEnvelope<ClientRecord, Record>::kind, true);
    writer.define("enum ClientRecord", variant, native_source<Record>());
    alternatives << variant << "(" << name << "),\n";
    if constexpr (!std::same_as<Record, Interaction>)
      parsers << name << "::CLIENT_KIND => " << name
              << "::from_application_value(payload).map(Self::" << variant << "),\n";
  });
  writer.output() << "#[cfg(test)]\n#[derive(Debug, PartialEq)]\npub(crate) enum ClientRecord {\n"
                  << alternatives.view()
                  << "}\n#[cfg(test)]\nimpl ClientRecord { pub(crate) fn from_named(kind: &str, "
                     "payload: Value) -> Result<Self, String> { match kind {\n"
                  << parsers.view()
                  << "_ => Err(format!(\"unexpected outbound record {kind}\")), } } }\n";
  writer.define("module", "encode_interaction_record", "canonical numeric interaction envelope");
  writer.define("module", "interaction_endpoint", "canonical numeric interaction dispatch");
  writer.define("module", "interaction_opcode", "canonical numeric interaction identity");
  writer.define("module", "INTERACTION_COUNT", "canonical numeric interaction count");
  auto& output = writer.output();
  output
      << "pub const INTERACTION_COUNT: usize = " << count
      << ";\n"
         "pub const fn interaction_endpoint(opcode: u64) -> Option<u64> { match opcode {\n"
      << endpoints.view()
      << "_ => None } }\n"
         "pub const fn interaction_opcode(endpoint: u64) -> Option<usize> { match endpoint {\n"
      << opcodes.view()
      << "_ => None } }\n"
         "pub(crate) fn encode_interaction_record(input: "
         "crate::protocol::client_records::InteractionInput<'_>, output: &mut Vec<u8>) -> "
         "Result<(), crate::protocol::ProtocolError> {\n"
         "use crate::protocol::{ProtocolError, client_records::InteractionInput};\n"
         "let (endpoint, value, owned) = match input {\n"
         "InteractionInput::Owned(record) => (record.endpoint_id, record.value.0.as_slice(), "
         "true),\n"
         "InteractionInput::Borrowed(endpoint, value) => (endpoint, value, false), };\n"
         "if owned && endpoint == 0 { return Err(ProtocolError(\"interaction endpoint is "
         "invalid\".into())) }\n"
         "let opcode = interaction_opcode(endpoint);\n"
         "let unknown = || ProtocolError(\"unknown interaction endpoint\".into());\n"
         "if !owned && opcode.is_none() { return Err(unknown()); }\n"
         "if value.len() > MAX_INTENT_VALUE_BYTES { return Err(ProtocolError(\"interaction byte "
         "capacity exceeded\".into())) }\n"
         "let opcode = opcode.ok_or_else(unknown)? as u64;\n"
         "output.clear(); crate::protocol::client_records::reserve(output, value.len() + "
         "crate::protocol::cbor::head_len(value.len() as u64) + "
      << cbor::BorrowedByteRecord<CompactInteraction, &CompactInteraction::value>::EncodedCapacity(
             0U) -
             1U
      << ", MAX_RECORD_WIRE_BYTES)?;\nuse crate::protocol::cbor::head;\nhead(4, "
      << reflect::record_field_count<CompactInteraction>() << ", output);\n";
  reflect::visit_record_fields<CompactInteraction>([&]<class Field>(const auto& fact) {
    const auto member = rust_identifier(fact.member_name, false);
    if constexpr (cbor::reflected_byte_sequence<typename Field::member_type>)
      output << "head(2, " << member << ".len() as u64, output); output.extend_from_slice("
             << member << ");\n";
    else
      output << "crate::protocol::client_records::Compact::compact(&" << member << ", output)?;\n";
  });
  output << "Ok(()) }\n";
}
}  // namespace record_emission

namespace binding {
/// Project integration senders, progress, scenarios and writer coordination from native
/// declarations.
inline void emit_integration_control(ApplicationBindingWriter& writer) {
  auto& output = writer.output();
  const auto kind_type = rust_type<contracts::IntegrationControlKind>();
  const auto sender = rust_type<contracts::IntegrationSender>();
  emit_enum_declaration<contracts::IntegrationSender>(writer, sender);
  /// Progress class supplying both the encoded bits and the symbolic receipt name.
  using Progress = contracts::IntegrationProgressClass;
  const auto progress = rust_type<Progress>();
  emit_enum_declaration<Progress>(writer, progress);
  for (const auto name : {"STEP", "bits", "symbol"})
    writer.define("impl " + progress, name, "integration progress encoding");
  output << "impl " << progress
         << " { pub const STEP: u64 = " << contracts::kIntegrationProgressStep
         << ";\npub const fn bits(self) -> u64 { match self {\n";
  ApplicationBindingSection progress_symbols;
  for (const auto entry : reflect::enum_entries<Progress>()) {
    const auto arm = "Self::" + rust_identifier(entry.name, true) + " => ";
    output << arm << static_cast<std::uint64_t>(entry.value) << ",\n";
    progress_symbols << arm << std::quoted(entry.name) << ",\n";
  }
  output << "} }\npub const fn symbol(self) -> &'static str { match self {\n"
         << progress_symbols.view() << "} } }\n";
  emit_budget(writer, "INTEGRATION_FAILURE_MAX_BYTES", contracts::kIntegrationFailureMaxBytes,
              "canonical failure receipt byte limit");
  const auto kind = rust_identifier(
      reflect::materialized_member_name<contracts::integration_receipt::discriminant>(), false);
  writer.function("integration_receipt_valid", "canonical integration receipt policy", true)
      << "(receipt: &" << rust_type<contracts::IntegrationControlReceipt>()
      << ", sender: " << sender << ") -> bool { match receipt." << kind << " {\n";
  contracts::integration_receipt::visit_checks([&]<auto, auto Sender>(const auto name,
                                                                      auto visit_fields) {
    output << kind_type << "::" << rust_identifier(name, true) << " => matches!(sender, " << sender
           << "::" << rust_variant(Sender) << ")";
    visit_fields([&]<class Field, auto Bounds>(const auto member) {
      const auto value = "receipt." + rust_identifier(member, false) +
                         (std::same_as<typename Field::member_type, std::string> ? ".len()" : "");
      if constexpr (Bounds.minimum == Bounds.maximum) {
        output << " && " << value << " == " << Bounds.minimum;
      } else {
        if constexpr (Bounds.minimum != 0U)
          output << " && " << value << " >= " << Bounds.minimum;
        if constexpr (Bounds.maximum != Bounds.unlimited)
          output << " && " << value << " <= " << Bounds.maximum;
      }
    });
    output << ",\n";
  });
  output << "} }\n";
  /// Screen scenarios mapped to their script names and fixture-weight policy.
  using Screen = contracts::IntegrationScreenScenario;
  const auto screen = rust_type<Screen>();
  emit_enum_declaration<Screen>(writer, screen);
  writer.define("impl " + screen, "from_name", "integration screen script names");
  writer.define("impl " + screen, "uses_fixture_weights", "integration screen artifact selection");
  output << "impl " << screen << " { pub fn from_name(name: &str) -> Option<Self> { match name {\n";
  ApplicationBindingSection weights;
  for (const auto entry : contracts::integration_screen_scenarios()) {
    const auto variant = rust_variant(entry.value);
    output << std::quoted(entry.name) << " => Some(Self::" << variant << "),\n";
    weights << "Self::" << variant << " => "
            << (contracts::integration_screen_uses_fixture_weights(entry.value) ? "true" : "false")
            << ",\n";
  }
  output << "_ => None, } }\npub const fn uses_fixture_weights(self) -> bool { match self {\n"
         << weights.view() << "} } }\n";
  /// Writer synchronization points mapped to ordinals for the selected screen.
  using Gate = contracts::IntegrationWriterGate;
  const auto gate = rust_type<Gate>();
  emit_enum_declaration<Gate>(writer, gate);
  writer.define("impl " + gate, "ordinal", "integration sample writer position");
  output << "impl " << gate << " { pub const fn ordinal(self, screen: Option<" << screen
         << ">) -> u32 { match (self, screen) {\n";
  for (const auto entry : reflect::enum_entries<Gate>()) {
    const auto pattern = "(Self::" + rust_identifier(entry.name, true) + ", ";
    output << pattern << "None) => "
           << contracts::integration_writer_ordinal(entry.value, std::nullopt) << ",\n";
    for (const auto scenario : reflect::enum_entries<Screen>())
      output << pattern << "Some(" << screen << "::" << rust_identifier(scenario.name, true)
             << ")) => " << contracts::integration_writer_ordinal(entry.value, scenario.value)
             << ",\n";
  }
  output << "} } }\n";
  writer.define("module", "INTEGRATION_MASK_MONITOR_RESUME", "integration mask monitor position");
  writer.define("module", "INTEGRATION_FIRST_KEYPOINT_ARTIFACT",
                "integration keypoint artifact start");
  output << "pub const INTEGRATION_MASK_MONITOR_RESUME: u32 = "
         << contracts::kIntegrationMaskMonitorResume << ";\n"
         << "pub const INTEGRATION_FIRST_KEYPOINT_ARTIFACT: u32 = "
         << contracts::kIntegrationFirstKeypointArtifact << ";\n";
}

/// Generate typed endpoint encoders and require one unambiguous workspace mouse route per visual
/// source.
template <class Composition>
void emit_endpoints(ApplicationBindingWriter& writer) {
  /// Enumerate request and interaction methods reachable through this application.
  using Schema = ApplicationSchema<Composition>;
  auto& output = writer.output();
  writer.define("module", "APPLICATION_REQUEST_FIELDS", "generated request-field metadata");
  output << "#[derive(Debug, Clone, Copy, PartialEq)]\n";
  emit_metadata_struct(writer, "FieldFact", "generated request-field metadata",
                       {{"endpoint_id", "u64"},
                        {"field_id", "u64"},
                        {"name", "&'static str"},
                        {.constraints = ConstraintNames::Compact},
                        {"presentation", "&'static str"},
                        {"file_dialog_identity", "bool"},
                        {"settings_update_values", "bool"}});
  output << "pub static APPLICATION_REQUEST_FIELDS: &[FieldFact] = &[\n";
  ApplicationBindingSection encoders;
  Schema::VisitEndpoints([&]<class Endpoint>() {
    const auto function = application_encoder_name<Endpoint>();
    writer.define("module", function,
                  "endpoint encoder " + std::string(Endpoint::system_cell::name) + "." +
                      std::string(Endpoint::name));
    if constexpr (Endpoint::interaction) {
      encoders << "pub fn " << function
               << "(request: " << rust_type<typename Endpoint::request_type>()
               << ") -> Result<crate::protocol::client_records::ScheduledInteraction, "
                  "crate::protocol::ProtocolError> { "
                  "Ok(crate::protocol::client_records::ScheduledInteraction { record: Interaction "
                  "{ endpoint_id: "
               << Endpoint::stable_id
               << ", value: "
                  "crate::application_codec::ByteBuffer(crate::protocol::client_records::compact_"
                  "bytes(&request)?) }, replaceable: "
               << (Endpoint::replaceable ? "true" : "false") << " }) }\n";
      writer.define("module", function + "_into",
                    "retained compact endpoint encoder " + std::string(Endpoint::name));
      encoders << "pub fn " << function << "_into(request: &"
               << rust_type<typename Endpoint::request_type>()
               << ", scratch: &mut Vec<u8>, output: &mut Vec<u8>) -> Result<(), "
                  "crate::protocol::ProtocolError> { "
                  "crate::protocol::client_records::encode_compact_interaction("
               << Endpoint::stable_id << ", request, scratch, output) }\n";
    } else {
      encoders << "pub fn " << function << "(correlation: u64";
      if constexpr (Endpoint::signature::has_request)
        encoders << ", request: " << rust_type<typename Endpoint::request_type>();
      encoders << ") -> EncodedApplicationIntent { EncodedApplicationIntent { endpoint: "
               << "ApplicationIntentEndpoint::"
               << rust_identifier(Endpoint::system_cell::name, true)
               << rust_identifier(Endpoint::name, true)
               << ", record: Intent { correlation, endpoint_id: " << Endpoint::stable_id
               << ", fields: vec![\n";
    }
    Schema::template VisitRequestFields<Endpoint>(
        [&]<class Owner, class Declaration>(const auto& fact) {
          output << "FieldFact { endpoint_id: " << fact.endpoint_id
                 << ", field_id: " << fact.stable_id << ", name: \"" << fact.name << "\", ";
          emit_constraint_fields(output, fact.constraint, ConstraintNames::Compact);
          output << ", presentation: \"" << reflect::enum_name(fact.presentation)
                 << "\", file_dialog_identity: " << (fact.file_dialog_identity ? "true" : "false")
                 << ", settings_update_values: " << (fact.settings_update_values ? "true" : "false")
                 << " },\n";
          if constexpr (!Endpoint::interaction)
            encoders << "IntentField { field_id: " << fact.stable_id << ", value: request."
                     << rust_identifier(fact.name, false) << ".into_application_value() },\n";
        });
    if constexpr (!Endpoint::interaction)
      encoders << "] } } }\n";
  });
  output << "];\n" << encoders.view();
  writer.function("default_workspace_mouse", "canonical workspace mouse defaults")
      << "() -> WorkspaceMouse { ";
  emit_catalog_value(output, WorkspaceMouse{});
  output << " }\n";
  ApplicationBindingSection scheduled, retained, endpoint_ids;
  Schema::VisitVisualSources([&]<class Cell, std::meta::info, class Projection>() {
    /// Unique mouse interaction associated with the current visual system, or void for an invalid
    /// mapping.
    using Endpoint =
        typename ApplicationIntentSurface<Composition>::template unique_interaction<Cell,
                                                                                    WorkspaceMouse>;
    if constexpr (std::is_void_v<Endpoint>) {
      throw std::logic_error(
          "Each workspace source must declare exactly one canonical mouse endpoint");
    } else {
      const auto source = "PresentationSourceKind::" + rust_variant(Projection::kind) + " => ";
      const auto encoder = application_encoder_name<Endpoint>();
      scheduled << source << encoder << "(mouse),\n";
      retained << source << encoder << "_into(mouse, scratch, output),\n";
      endpoint_ids << source << "Some(" << Endpoint::stable_id << "),\n";
    }
  });
  const auto emit_mouse = [&](std::string_view function, std::string_view signature,
                              std::string_view cases) {
    writer.function(function, "canonical workspace mouse encoder")
        << signature << "crate::protocol::ProtocolError> { match mouse.source {\n"
        << cases
        << "_ => Err(crate::protocol::ProtocolError(\"Workspace source is unavailable\".into())), "
           "} }\n";
  };
  emit_mouse(
      "encode_workspace_mouse",
      "(mouse: WorkspaceMouse) -> Result<crate::protocol::client_records::ScheduledInteraction, ",
      scheduled.view());
  emit_mouse("encode_workspace_mouse_into",
             "(mouse: &WorkspaceMouse, scratch: &mut Vec<u8>, output: &mut Vec<u8>) -> Result<(), ",
             retained.view());
  writer.function("workspace_mouse_endpoint", "canonical workspace input observation endpoint")
      << "(source: PresentationSourceKind) -> Option<u64> { match source {\n"
      << endpoint_ids.view() << "_ => None, } }\n";
}

/// Generate Rust compact encoding implementations recursively for supported interaction payloads.
class CompactEmitter final {
  /// Borrowed stream receiving compact codec implementations.
  std::ostream& output_;
  /// Native type identities already visited, preventing duplicate generated implementations.
  std::set<std::string> compact_types_;

public:
  /// Start a compact encoder pass against a borrowed output stream.
  explicit CompactEmitter(std::ostream& output) : output_(output) {}

  /// Traverse nested compact payloads and emit implementations once. Unsupported shapes fail at
  /// compile time.
  template <class Value>
  void EmitCompactType() {
    /// Unqualified value used to choose compact encoding rules.
    using Type = std::remove_cvref_t<Value>;
    /// Access the compact shape definitions shared with native decoding.
    namespace cbor = frameworks::serialization;
    constexpr auto shape = cbor::compact_shape<Type>;
    static_assert(shape != cbor::CompactShape::Unsupported, "unsupported compact Rust projection");
    if constexpr (shape == cbor::CompactShape::Optional) {
      EmitCompactType<typename schema::Optional<Type>::value_type>();
    } else if constexpr (shape == cbor::CompactShape::Sequence) {
      EmitCompactType<typename schema::Sequence<Type>::value_type>();
    } else if constexpr (shape == cbor::CompactShape::Variant) {
      if (!compact_types_.insert(native_source<Type>()).second)
        return;
      schema::Variant<Type>::Visit([&]<class Alternative>() { EmitCompactType<Alternative>(); });
      output_ << "impl crate::protocol::client_records::Compact for " << rust_type<Type>()
              << " { fn compact(&self, bytes: &mut Vec<u8>) -> Result<(), "
                 "crate::protocol::ProtocolError> { "
                 "crate::protocol::client_records::compact_head(4, 2, bytes)?; match self {\n";
      std::size_t opcode = 0U;
      schema::Variant<Type>::Visit([&]<class Alternative>() {
        const auto source = frameworks::serialization::reflected_schema_type_name<Alternative>();
        output_
            << "Self::" << rust_identifier(source, true)
            << "(value) => { crate::protocol::client_records::compact_head(0, " << opcode++
            << ", bytes)?; crate::protocol::client_records::Compact::compact(value, bytes) },\n";
      });
      output_ << "} } }\n";
    } else if constexpr (shape == cbor::CompactShape::Enum) {
      if (!compact_types_.insert(native_source<Type>()).second)
        return;
      output_ << "impl crate::protocol::client_records::Compact for " << rust_type<Type>()
              << " { fn compact(&self, bytes: &mut Vec<u8>) -> Result<(), "
                 "crate::protocol::ProtocolError> { let value: "
              << (std::is_signed_v<std::underlying_type_t<Type>> ? "i64" : "u64")
              << " = match self {\n";
      for (const auto entry : reflect::enum_entries<Type>()) {
        output_ << "Self::" << rust_identifier(entry.name, true) << " => ";
        if constexpr (std::is_signed_v<std::underlying_type_t<Type>>)
          output_ << static_cast<std::int64_t>(entry.value);
        else
          output_ << static_cast<std::uint64_t>(entry.value);
        output_ << ",\n";
      }
      output_ << "}; crate::protocol::client_records::Compact::compact(&value, bytes) } }\n";
    } else if constexpr (shape == cbor::CompactShape::Object) {
      if (!compact_types_.insert(native_source<Type>()).second)
        return;
      reflect::visit_record_fields<Type>([&]<class Declaration>(const auto&) {
        EmitCompactType<typename Declaration::member_type>();
      });
      output_ << "impl crate::protocol::client_records::Compact for " << rust_type<Type>()
              << " { fn compact(&self, bytes: &mut Vec<u8>) -> Result<(), "
                 "crate::protocol::ProtocolError> { "
                 "crate::protocol::client_records::compact_head(4, "
              << reflect::record_field_count<Type>() << ", bytes)?;\n";
      visit_rust_fields<Type>([&]<class Field, class>(const auto& fact, const std::string& member) {
        if (fact.constraint != reflect::FieldConstraint{}) {
          output_ << "(|| -> Result<(), String> {\n";
          emit_constraint<Field>(output_, "self." + member, fact.constraint);
          output_ << "Ok(()) })().map_err(crate::protocol::ProtocolError)?;\n";
        }
        output_ << "crate::protocol::client_records::Compact::compact(&self." << member
                << ", bytes)?;\n";
      });
      output_ << "Ok(()) } }\n";
    }
  }
};

/// Emit snapshot defaults for each reflected system in the application schema.
template <class Schema>
void emit_snapshot_defaults(ApplicationBindingWriter& writer) {
  auto& output = writer.output();
  writer.define("module", "application_snapshot_defaults", "canonical snapshot defaults");
  output << "#[derive(Debug, Clone, PartialEq)]\n";
  emit_metadata_struct(writer, "SnapshotDefaultFact", "canonical snapshot defaults",
                       {{"system_id", "u64"}, {"value", "ApplicationSnapshot"}});
  output << "pub fn application_snapshot_defaults() "
            "-> Result<Vec<SnapshotDefaultFact>, String> { Ok(vec![\n";
  Schema::VisitSnapshotDefaults([&]<class SystemCell, class Value>(const Value& value) {
    auto encoded = frameworks::serialization::reflected_value(value);
    if (!encoded)
      throw std::logic_error("unsupported snapshot default for `" + std::string(SystemCell::name) +
                             "`");
    output << "SnapshotDefaultFact { system_id: " << SystemCell::stable_id
           << ", value: ApplicationSnapshot::" << rust_identifier(SystemCell::name, true)
           << "(FromApplicationValue::from_application_value(";
    emit_rust_value(output, *encoded);
    output << ")?) },\n";
  });
  output << "]) }\n";
}

/// Generate typed request or settings defaults with corresponding field identities and value facts.
template <class Fact, class Schema>
void emit_field_defaults(ApplicationBindingWriter& writer, auto& types) {
  constexpr bool request = std::same_as<Fact, ApplicationRequestFieldFact>;
  static_assert(request || std::same_as<Fact, contracts::SettingsDefaultFact>);
  const std::string name = request ? "RequestDefault" : "SettingsDefault";
  const std::string fact_type = name + "Fact";
  const auto getter = request ? "application_request_defaults" : "application_settings_defaults";
  const auto origin = request ? "canonical request defaults" : "canonical settings defaults";
  writer.define("module", name, origin);
  writer.define("module", getter, origin);
  ApplicationBindingSection variants, functions, facts;
  const auto append = [&]<class Value>(const Fact& fact, std::string_view path,
                                       const Value& value) {
    types.template EmitType<Value>();
    const auto type = rust_type<Value>();
    const auto variant = rust_identifier(path, true);
    const auto function =
        (request ? "default_request_" : "default_") + rust_identifier(path, false);
    const auto source = (request ? "request default " : "settings default ") + std::string(path);
    writer.define("enum " + name, variant, source);
    variants << "    " << variant << "(" << type << "),\n";
    emit_default_function(writer, functions, function, source, type, value);
    if constexpr (request)
      facts << "RequestDefaultFact { endpoint_id: " << fact.endpoint_id << ", field_id: ";
    else
      facts << "SettingsDefaultFact { stable_field_id: ";
    facts << fact.stable_id << ", path: " << std::quoted(path) << ", value: " << name
          << "::" << variant << "(" << function << "()?) },\n";
  };
  if constexpr (request) {
    Schema::VisitEndpoints([&]<class Endpoint>() {
      Schema::template VisitRequestDefaults<Endpoint>(
          [&]<class Owner, class Declaration, class Member>(const auto& fact, const Member& value) {
            const auto path = std::string(Endpoint::system_cell::name) + "." +
                              std::string(Endpoint::name) + "." + std::string(fact.name);
            append(fact, path, value);
          });
    });
  } else {
    Schema::VisitApplicationSettingsDefaults(
        [&]<class Owner, class Declaration, class Member>(const auto& fact, const Member& value) {
          append(fact, fact.path, value);
        });
  }
  auto& output = writer.output();
  output << "#[derive(Debug, Clone, PartialEq)]\npub enum " << name << " {\n"
         << variants.view() << "}\n#[derive(Debug, Clone, PartialEq)]\n";
  if constexpr (request)
    emit_metadata_struct(
        writer, fact_type, origin,
        {{"endpoint_id", "u64"}, {"field_id", "u64"}, {"path", "&'static str"}, {"value", name}});
  else
    emit_metadata_struct(writer, fact_type, origin,
                         {{"stable_field_id", "u64"}, {"path", "&'static str"}, {"value", name}});
  output << functions.view() << "pub fn " << getter << "() -> Result<Vec<" << fact_type
         << ">, String> { Ok(vec![\n"
         << facts.view() << "]) }\n";
}
}  // namespace binding
}  // namespace mmltk::controller::browser
