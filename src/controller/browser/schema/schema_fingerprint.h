#pragma once
#include <array>
#include <charconv>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <meta>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <variant>
#include "mmltk/frameworks/reflection/member_path.h"
#include "application_schema.h"
#include "value_schema.h"
#include "controller/browser/client_record.h"
#include "controller/contracts/application_boundary.h"
#include "controller/contracts/integration_control.h"
#include "controller/contracts/settings/settings_projection.h"
#include "controller/contracts/workflow/source_selection.h"
#include "controller/contracts/visual_source.h"
#include "controller/contracts/workflow/workflows.h"
#include "controller/presentation/visual/visual_system_types.h"
#include "frameworks/reflection/field_policy.h"
#include "frameworks/reflection/record_projection.h"
#include "frameworks/reflection/reflected_field_policy.h"
#include "frameworks/reflection/reflection_metadata.h"
#include "frameworks/serialization/cbor_field_annotations.h"
#include "frameworks/serialization/cbor_wire.h"
#include "frameworks/serialization/reflected_cbor.h"

namespace mmltk::controller::browser {
namespace application_schema_detail {
/// Read the canonical member policies and enum entries used in compatibility checks.
namespace reflect = frameworks::reflection;
/// Use the serialization layer's names and annotations when describing application values.
namespace serial = frameworks::serialization;

/// Accumulate an order-sensitive application compatibility marker without storing a copy of the
/// schema.
class FingerprintSink final {
public:
  /// Begin with the application schema label to distinguish this stream from unrelated identities.
  FingerprintSink() { append("mmltk.application.schema"); }

  /// Append the byte length before the text so adjacent names have distinct boundaries.
  void append(const std::string_view value) noexcept {
    append_number(value.size());
    for (const unsigned char byte : value)
      append_byte(byte);
  }

  /// Append the full integer width in least-significant-byte order.
  template <std::integral Value>
    requires(!std::same_as<Value, bool>)
  void append_number(const Value value) noexcept {
    /// Unsigned representation preserving the original width while extracting bytes.
    using Unsigned = std::make_unsigned_t<Value>;
    auto bits = static_cast<Unsigned>(value);
    for (std::size_t index = 0U; index < sizeof(bits); ++index) {
      append_byte(static_cast<std::uint8_t>(bits & 0xffU));
      bits >>= 8U;
    }
  }

  /// Append the hexadecimal character representation when floating conversion succeeds.
  template <std::floating_point Value>
  void append_number(const Value value) noexcept {
    std::array<char, 64U> text{};
    const auto result =
        std::to_chars(text.data(), text.data() + text.size(), value, std::chars_format::hex);
    if (result.ec == std::errc{})
      append(std::string_view(text.data(), static_cast<std::size_t>(result.ptr - text.data())));
  }

  /// Encode each flag using a single zero or one byte.
  void append_number(const bool value) noexcept { append_byte(value ? 1U : 0U); }

  /// Return both accumulated words by value without ending the stream.
  [[nodiscard]] std::array<std::uint64_t, 2U> words() const noexcept { return words_; }

private:
  /// Fold one byte into both running words in input order.
  void append_byte(const std::uint8_t value) noexcept {
    words_[0] = (words_[0] ^ value) * 1099511628211ULL;
    words_[1] = (words_[1] ^ value) * 1099511628211ULL;
  }

  /// Separately initialized accumulators retained across all schema sections.
  std::array<std::uint64_t, 2U> words_{14695981039346656037ULL, 7809847782465536322ULL};
};

/// Include every supported native constraint scalar in materialized member order.
inline void append_constraint(FingerprintSink& sink, const reflect::FieldConstraint& constraint) {
  reflect::visit_materialized_members<reflect::FieldConstraint>([&]<class Field>(const auto&) {
    /// Declared constraint scalar checked against the supported flag, size and numeric bound types.
    using Type = typename Field::member_type;
    static_assert(std::same_as<Type, bool> || std::same_as<Type, std::size_t> ||
                      std::same_as<Type, long double>,
                  "unsupported schema constraint scalar");
    sink.append_number(constraint.*Field::pointer);
  });
}

/// Append typed values recursively, using canonical bytes for opaque relation storage. Unsupported
/// types fail compilation and opaque encoding failures throw.
template <class Value>
void append_value(FingerprintSink& sink, const Value& value) {
  /// Unqualified stored value used to choose the scalar, collection or record representation.
  using Type = std::remove_cvref_t<Value>;
  if constexpr (std::same_as<Type, bool> || std::is_arithmetic_v<Type>) {
    sink.append_number(value);
  } else if constexpr (std::is_enum_v<Type>) {
    sink.append_number(static_cast<std::underlying_type_t<Type>>(value));
  } else if constexpr (std::same_as<Type, std::string> || std::same_as<Type, std::string_view>) {
    sink.append(value);
  } else if constexpr (std::same_as<Type, std::filesystem::path>) {
    sink.append(value.native());
  } else if constexpr (Optional<Type>::value) {
    sink.append_number(value.has_value());
    if (value)
      append_value(sink, *value);
  } else if constexpr (Sequence<Type>::value) {
    sink.append_number(value.size());
    for (const auto& item : value)
      append_value(sink, item);
  } else if constexpr (Variant<Type>::value) {
    sink.append_number(value.index());
    std::visit([&](const auto& item) { append_value(sink, item); }, value);
  } else if constexpr (reflect::kOpaqueRelationStorage<Type>) {
    // Opaque storage has one sealed serialization boundary; fingerprints consume
    // its canonical bytes without exposing private relation state to schema clients.
    wire::ByteBuffer bytes;
    if (!serial::encode(value, bytes, {.max_bytes = 1024U, .max_items = 16U, .max_depth = 4U}))
      throw std::logic_error("invalid opaque settings default");
    sink.append_number(bytes.size());
    for (const auto byte : bytes)
      sink.append_number(std::to_integer<std::uint8_t>(byte));
  } else if constexpr (ReflectedObject<Type>) {
    auto visitor = [&]<class Owner, class Declaration>(const auto& fact) {
      sink.append(fact.member_name);
      append_value(sink, value.*Declaration::pointer);
    };
    reflect::visit_owned_record_fields<Type>(visitor);
  } else {
    static_assert(!sizeof(Type), "unsupported reflected catalog row field type");
  }
}

/// Include the integration command count, names, values and declared policies in the compatibility
/// marker.
template <class Kind>
  requires std::is_enum_v<Kind>
void append_integration_command_policy(FingerprintSink& sink) {
  sink.append("integration-command-policy");
  sink.append_number(reflect::kReflectedEnumEntries<Kind>.size());
  contracts::visit_integration_commands<Kind>([&]<auto Value, auto Policy>(const auto name) {
    sink.append(name);
    append_value(sink, Value);
    append_value(sink, Policy);
  });
}

/// Include dynamic values recursively, distinguishing storage kinds, integer widths and collection
/// order.
inline void append_wire_value(FingerprintSink& sink, const wire::Value& value) {
  std::visit(
      [&](const auto& storage) {
        /// Active wire alternative used to select the value tag and payload representation.
        using Type = std::remove_cvref_t<decltype(storage)>;
        if constexpr (std::same_as<Type, std::monostate>) {
          sink.append("null");
          return;
        } else if constexpr (std::same_as<Type, bool>) {
          sink.append("boolean");
          sink.append_number(storage);
        } else if constexpr (std::is_arithmetic_v<Type>) {
          sink.append(std::is_floating_point_v<Type> ? "floating" : "integer");
          sink.append_number(sizeof(Type));
          sink.append_number(std::is_signed_v<Type>);
          sink.append_number(storage);
        } else if constexpr (std::same_as<Type, std::string>) {
          sink.append("text");
          sink.append(storage);
        } else if constexpr (std::same_as<Type, wire::Value::Bytes>) {
          sink.append("bytes");
          sink.append_number(storage.size());
          for (const std::byte byte : storage)
            sink.append_number(std::to_integer<std::uint8_t>(byte));
        } else if constexpr (std::same_as<Type, wire::Value::Array>) {
          sink.append("array");
          sink.append_number(storage.size());
          for (const auto& item : storage)
            append_wire_value(sink, item);
        } else {
          static_assert(std::same_as<Type, wire::Value::Object>);
          sink.append("object");
          sink.append_number(storage.size());
          for (const auto& [name, item] : storage) {
            sink.append(name);
            append_wire_value(sink, item);
          }
        }
      },
      value.storage);
}

/// Capture schema-relevant annotation values including defaults, catalog identity and field
/// semantics.
template <class Annotation>
void append_annotation(FingerprintSink& sink, const Annotation& annotation) {
  /// Unqualified annotation type used to select its compatibility contribution.
  using A = std::remove_cvref_t<Annotation>;
  if constexpr (requires { requires A::binding_generation_only; })
    return;
  static_assert(std::meta::has_identifier(^^A),
                "wire annotations require canonical declaration identifiers");
  sink.append(std::meta::identifier_of(^^A));
  if constexpr (reflect::MinimumAnnotation<A> || reflect::MaximumAnnotation<A> ||
                reflect::MinBytesAnnotation<A> || reflect::MaxBytesAnnotation<A> ||
                reflect::MaxItemsAnnotation<A>) {
    sink.append_number(annotation.value);
  } else if constexpr (reflect::PresentationAnnotation<A>) {
    sink.append_number(static_cast<std::uint8_t>(A::kind));
  } else if constexpr (contracts::reflection::is_feature_scope_annotation<A>) {
    sink.append_number(annotation.values.size());
    for (const auto feature : annotation.values)
      sink.append_number(static_cast<std::uint8_t>(feature));
  } else if constexpr (std::same_as<A, contracts::PredictionSourcePath>) {
    sink.append_number(static_cast<std::uint8_t>(annotation.kind));
  } else if constexpr (contracts::reflection::is_file_dialog_annotation<A>) {
    sink.append(A::title);
    sink.append(A::filter);
    sink.append(A::pattern);
    sink.append_number(static_cast<std::uint8_t>(annotation.mode));
  } else if constexpr (serial::is_exact_string_annotation<A>) {
    sink.append(annotation.view());
  } else if constexpr (serial::is_default_value_annotation<A>) {
    /// Native default value type distinguishing numeric, enum and text representations.
    using Default = std::remove_cvref_t<decltype(A::value)>;
    if constexpr (std::is_arithmetic_v<Default>)
      sink.append_number(A::value);
    else if constexpr (std::is_enum_v<Default>)
      sink.append_number(static_cast<std::underlying_type_t<Default>>(A::value));
    else
      sink.append(std::string_view(A::value));
  } else if constexpr (std::same_as<A, contracts::reflection::OperationStateField>) {
    sink.append_number(static_cast<std::uint8_t>(annotation.semantic));
  } else if constexpr (std::same_as<A, contracts::reflection::ProgressField>) {
    sink.append_number(static_cast<std::uint8_t>(annotation.semantic));
  } else if constexpr (reflect::is_catalog_provider_annotation<A>) {
    /// Catalog declaration validated before its identity enters the schema marker.
    using Provider = typename A::provider_type;
    static_assert(ProjectableCatalogProvider<Provider>,
                  "catalog provider lacks the typed projection surface");
    static_assert(Provider::valid(), "reflected catalog provider is invalid");
    sink.append(Provider::identity);
  } else if constexpr (reflect::kFixedTextAnnotation<A>) {
    sink.append_number(annotation.capacity);
    sink.append_number(static_cast<std::uint8_t>(annotation.characters));
  }
}

/// Visit an individual declaration's annotation sequence using the common encoding rules.
template <class Declaration>
void append_annotations(FingerprintSink& sink) {
  Declaration::VisitAnnotations(
      [&]<class Annotation>(const Annotation& annotation) { append_annotation(sink, annotation); });
}

/// Include a request field's owner, identity, spelling, policy and annotations.
template <class Declaration>
void append_request_field_fingerprint(FingerprintSink& sink,
                                      const ApplicationRequestFieldFact& field) {
  sink.append("request-field");
  sink.append_number(field.endpoint_id);
  sink.append_number(field.stable_id);
  sink.append(field.name);
  append_constraint(sink, field.constraint);
  sink.append_number(static_cast<std::uint8_t>(field.presentation));
  sink.append_number(field.file_dialog_identity);
  sink.append_number(field.settings_update_values);
  append_annotations<Declaration>(sink);
}

/// Describe a reachable type recursively, preserving container shape, enum representation and field
/// metadata.
template <class Value>
void append_type(FingerprintSink& sink) {
  /// Underlying declared value after removing top-level reference and qualifier differences.
  using Type = std::remove_cvref_t<Value>;
  static_assert(
      valid_fixed_text_shape<Type>(),
      "fixed-text annotation requires matching char bytes, unsigned size, capacity, and policy");
  sink.append("type");
  // The local Type alias has no annotations of its own. Fingerprint the declaration it names.
  reflect::visit_annotations<std::meta::dealias(^^Type)>(
      [&](const auto& annotation) { append_annotation(sink, annotation); });
  if constexpr (Optional<Type>::value) {
    sink.append("optional");
    append_type<typename Optional<Type>::value_type>(sink);
  } else if constexpr (ByteSequence<Type>::value) {
    sink.append("bytes");
    sink.append_number(StaticArray<Type>::value);
    sink.append_number(ByteSequence<Type>::extent);
  } else if constexpr (Sequence<Type>::value) {
    sink.append("sequence");
    sink.append_number(StaticArray<Type>::value);
    sink.append_number(Sequence<Type>::bounded);
    sink.append_number(Sequence<Type>::extent);
    append_type<typename Sequence<Type>::value_type>(sink);
  } else if constexpr (std::is_enum_v<Type> && !std::same_as<Type, std::byte>) {
    sink.append("enum");
    /// Integer representation contributing the enum width, signedness and encoded values.
    using Underlying = std::underlying_type_t<Type>;
    sink.append_number(sizeof(Underlying));
    sink.append_number(std::is_signed_v<Underlying>);
    sink.append_number(reflect::enum_entries<Type>().size());
    for (const auto entry : reflect::enum_entries<Type>()) {
      sink.append(entry.name);
      sink.append_number(static_cast<Underlying>(entry.value));
    }
  } else if constexpr (Variant<Type>::value) {
    sink.append("variant");
    sink.append_number(std::variant_size_v<Type>);
    Variant<Type>::Visit([&]<class Alternative>() {
      static_assert(std::meta::has_identifier(^^Alternative),
                    "wire alternatives require canonical declaration identifiers");
      sink.append(std::meta::identifier_of(^^Alternative));
      append_type<Alternative>(sink);
    });
  } else if constexpr (ReflectedObject<Type> && !std::same_as<Type, std::string> &&
                       !std::same_as<Type, std::filesystem::path>) {
    sink.append("object");
    sink.append_number(reflect::record_field_count<Type>());
    reflect::visit_record_fields<Type>([&]<class Declaration>(const auto& fact) {
      /// Declared member type traversed as part of its enclosing record shape.
      using Field = typename Declaration::member_type;
      sink.append(fact.member_name);
      append_constraint(sink, fact.constraint);
      sink.append_number(static_cast<std::uint8_t>(fact.presentation));
      append_annotations<Declaration>(sink);
      append_type<Field>(sink);
    });
  } else if constexpr (std::same_as<Type, wire::Value> || std::same_as<Type, wire::FlatValue>) {
    sink.append(std::same_as<Type, wire::FlatValue> ? "flat-dynamic" : "dynamic");
  } else if constexpr (std::same_as<Type, std::string_view>) {
    sink.append("static-string");
  } else if constexpr (std::same_as<Type, std::string> ||
                       std::same_as<Type, std::filesystem::path>) {
    sink.append("text");
  } else if constexpr (std::same_as<Type, bool>) {
    sink.append("boolean");
  } else if constexpr (std::is_arithmetic_v<Type> || std::same_as<Type, std::byte>) {
    sink.append(std::is_floating_point_v<Type> ? "floating" : "integer");
    sink.append_number(sizeof(Type));
    sink.append_number(std::is_signed_v<Type>);
  } else {
    static_assert(!sizeof(Type), "unsupported reachable application boundary type");
  }
  sink.append("end-type");
}
}  // namespace application_schema_detail

/// Compact compatibility marker shared by native startup and the generated frontend.
struct ApplicationSchemaFingerprint final {
  /// Pair of 64-bit words compared when establishing schema compatibility.
  std::array<std::uint64_t, 2U> words{};
  /// Require both words to match exactly.
  constexpr bool operator==(const ApplicationSchemaFingerprint&) const noexcept = default;
};

namespace application_schema_detail {
/// Collect the composition's wire rules, declarations, defaults and catalogs. Reject zero and
/// colliding stable identities.
template <class Composition>
[[nodiscard]] FingerprintSink application_schema_sink() {
  /// Application metadata source used for the ordered compatibility traversal.
  using Schema = ApplicationSchema<Composition>;
  FingerprintSink sink;
  std::map<std::uint64_t, std::string> identities;
  const auto reserve_identity = [&identities](const std::uint64_t identity,
                                              const std::string& source) {
    if (identity == 0U)
      throw std::logic_error("application schema emitted a zero identity for " + source);
    const auto [prior, inserted] = identities.emplace(identity, source);
    if (!inserted)
      throw std::logic_error("application stable identity collision between " + prior->second +
                             " and " + source);
  };
  sink.append_number(kBrowserProtocolVersion);
  sink.append("positional-output-objects-v1");
  sink.append("compact-numeric-interactions");
  append_type<CompactInteraction>(sink);
  visit_interaction_opcodes<Composition>([&]<class Endpoint>(const auto opcode) {
    sink.append_number(opcode);
    sink.append_number(Endpoint::stable_id);
  });
  append_type<ClientRecord>(sink);
  append_type<ServerRecord>(sink);
  append_type<WorkspaceImageMetadata>(sink);
  sink.append("visual-source-projections");
  sink.append("checked-pixel-geometry-scale-v1");
  append_type<VisualSourceObservation>(sink);
  append_type<VisualCleanContentIdentity>(sink);
  sink.append_number(Schema::VisualSourceCount());
  for (const auto metadata : presentation_source_metadata) {
    sink.append(reflect::enum_name(metadata.kind));
    sink.append_number(metadata.session);
  }
  Schema::VisitVisualSources([&]<class Cell, std::meta::info, class Projection>() {
    append_type<typename Projection::image_type>(sink);
    /// Visual product type included with its producer's projection.
    using Image = typename Projection::image_type;
    if constexpr (requires { Image::output_scale; }) {
      sink.append("output-scale");
      sink.append_number(Image::output_scale);
    }
    sink.append_number(Cell::stable_id);
    sink.append(reflect::enum_name(Projection::kind));
    sink.append_number(Projection::identity.instance);
  });
  sink.append("visual-clean-content-relation");
  VisualCleanContentRelation::VisitMembers([&]<class Entry>() {
    constexpr auto source = reflect::reflected_member_path<VisualFrame, Entry::source>();
    constexpr auto destination =
        reflect::reflected_member_path<VisualCleanContentIdentity, Entry::destination>();
    sink.append(source.view());
    sink.append(destination.view());
  });
  constexpr auto fallback_source =
      reflect::reflected_member_path<VisualFrame,
                                     VisualCleanContentRelation::zero_fallback_source>();
  constexpr auto fallback_destination =
      reflect::reflected_member_path<VisualCleanContentIdentity,
                                     VisualCleanContentRelation::zero_fallback_destination>();
  sink.append("zero-fallback");
  sink.append(fallback_source.view());
  sink.append(fallback_destination.view());
  Schema::VisitSystems([&]<class SystemCell, std::meta::info Snapshot>() {
    /// System snapshot contract contributing its payload budget, type and default value.
    using Descriptor = SnapshotDescriptor<Snapshot>;
    reserve_identity(SystemCell::stable_id, "system " + std::string(SystemCell::name));
    sink.append("system");
    sink.append(SystemCell::name);
    sink.append_number(SystemCell::stable_id);
    sink.append_number(Descriptor::byte_budget);
    append_type<typename Descriptor::result_type>(sink);
    const typename Descriptor::result_type default_snapshot{};
    auto encoded = serial::reflected_value(default_snapshot);
    if (!encoded)
      throw std::logic_error("unsupported reflected snapshot default");
    sink.append("snapshot-default");
    sink.append_number(SystemCell::stable_id);
    append_wire_value(sink, *encoded);
  });
  Schema::VisitEndpoints([&]<class Endpoint>() {
    const std::string endpoint_source =
        "endpoint " + std::string(Endpoint::system_cell::name) + "." + std::string(Endpoint::name);
    reserve_identity(Endpoint::stable_id, endpoint_source);
    sink.append(Endpoint::interaction ? "interaction" : "intent");
    if constexpr (Endpoint::interaction)
      sink.append_number(Endpoint::replaceable);
    sink.append(Endpoint::system_cell::name);
    sink.append(Endpoint::name);
    sink.append_number(Endpoint::stable_id);
    if constexpr (Endpoint::signature::has_request) {
      Schema::template VisitRequestFields<Endpoint>(
          [&]<class Owner, class Declaration>(const ApplicationRequestFieldFact& field) {
            reserve_identity(field.stable_id, endpoint_source + "." + std::string(field.name));
            append_request_field_fingerprint<Declaration>(sink, field);
          });
      Schema::template VisitRequestDefaults<Endpoint>(
          [&]<class Owner, class Declaration, class Member>(
              const ApplicationRequestFieldFact& field, const Member& value) {
            sink.append("request-default");
            sink.append_number(field.endpoint_id);
            sink.append_number(field.stable_id);
            sink.append(field.name);
            auto encoded = serial::reflected_value(value);
            if (!encoded)
              throw std::logic_error("unsupported reflected request default");
            append_wire_value(sink, *encoded);
          });
      append_type<typename Endpoint::request_type>(sink);
    }
    if constexpr (!std::is_void_v<typename Endpoint::result_type>)
      append_type<typename Endpoint::result_type>(sink);
  });
  Schema::VisitEvents(
      [&]<class Identity, class Event>(const contracts::reflection::Event metadata) {
        reserve_identity(Identity::event_id, "event " + std::string(Identity::system_cell::name) +
                                                 "." + std::string(reflect::type_name<Event>()));
        sink.append("event");
        sink.append_number(Identity::system_id);
        sink.append_number(Identity::event_id);
        sink.append_number(static_cast<std::uint8_t>(metadata.delivery));
        append_type<Event>(sink);
      });
  Schema::VisitApplicationSettingsLeaves(
      [&]<class Owner, class Declaration, class Member>(const contracts::SettingsLeafFact& field) {
        reserve_identity(field.stable_id, "settings field " + std::string(field.path));
        sink.append("settings-field");
        sink.append(field.path);
        sink.append_number(field.stable_id);
        sink.append_number(field.mutable_leaf);
        sink.append_number(field.workflows.count);
        for (std::size_t index = 0U; index < field.workflows.count; ++index)
          sink.append_number(static_cast<std::uint8_t>(field.workflows.workflows[index]));
        append_constraint(sink, field.constraint);
        sink.append_number(static_cast<std::uint8_t>(field.presentation));
        sink.append(field.catalog_provider);
        append_annotations<Declaration>(sink);
        if (field.file_dialog) {
          sink.append("file-dialog");
          sink.append(field.file_dialog->title);
          sink.append(field.file_dialog->filter);
          sink.append(field.file_dialog->pattern);
          sink.append_number(static_cast<std::uint8_t>(field.file_dialog->mode));
        }
      });
  Schema::VisitApplicationSettingsDefaults(
      [&]<class Owner, class Declaration, class Member>(const contracts::SettingsDefaultFact& fact,
                                                        const Member& value) {
        sink.append("settings-default");
        sink.append_number(fact.stable_id);
        sink.append(fact.path);
        append_value(sink, value);
      });
  Schema::VisitCatalogProviders(
      [&]<class Provider, class Row>(const ApplicationCatalogProviderFact& provider) {
        reserve_identity(provider.stable_id, "catalog provider " + std::string(provider.name));
        sink.append("catalog-provider");
        sink.append(provider.name);
        sink.append(provider.identity);
        sink.append(provider.row_type);
        sink.append_number(provider.stable_id);
        append_type<Row>(sink);
        Schema::template VisitCatalogRows<Provider>(
            [&]<class ActualProvider, class ActualRow>(const ApplicationCatalogRowFact& fact,
                                                       const ActualRow& row) {
              reserve_identity(fact.stable_id, "catalog row " + std::string(provider.name) + "." +
                                                   std::string(fact.key));
              sink.append("catalog-row");
              sink.append_number(fact.provider_id);
              sink.append_number(fact.stable_id);
              sink.append(fact.key);
              sink.append_number(fact.index);
              append_value(sink, row);
            });
      });
  return sink;
}
}  // namespace application_schema_detail

/// Compute the composition marker once, including the integration command policy, then return the
/// cached words by value.
template <class Composition>
[[nodiscard]] ApplicationSchemaFingerprint application_schema_fingerprint() {
  static const ApplicationSchemaFingerprint fingerprint = [] {
    auto sink = application_schema_detail::application_schema_sink<Composition>();
    application_schema_detail::append_integration_command_policy<contracts::IntegrationControlKind>(
        sink);
    return ApplicationSchemaFingerprint{sink.words()};
  }();
  return fingerprint;
}
}  // namespace mmltk::controller::browser
