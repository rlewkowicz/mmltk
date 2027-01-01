#include "controller/application_systems.h"
#include "controller/contracts/integration_control.h"
#include "client_record.h"
#include "schema/application_schema.h"
#include <algorithm>
#include <array>
#include <concepts>
#include <exception>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>

namespace mmltk::controller::browser {
namespace {
/// Return a record error for an ordinary envelope without marking it as compact input.
[[nodiscard]] std::unexpected<RecordCodecError> failure(const wire::ErrorCode code) {
  return std::unexpected(RecordCodecError{code});
}

/// Reject zero or repeated identifiers before reporting an over-capacity request.
/// Check oversized input in bounded chunks without allocating in proportion to its size.
template <std::size_t Capacity, class Range, class Member>
[[nodiscard]] std::expected<void, RecordCodecError> check_identities(const Range& entries,
                                                                     Member member) {
  static_assert(Capacity > 0U);
  std::array<std::uint64_t, Capacity> ids;
  auto remaining = std::span{entries};
  while (!remaining.empty()) {
    const auto chunk = remaining.first(std::min(remaining.size(), ids.size()));
    auto used = std::span{ids}.first(chunk.size());
    std::ranges::transform(chunk, used.begin(), member);
    std::ranges::sort(used);
    if (!used.front() || std::ranges::adjacent_find(used) != used.end())
      return failure(wire::ErrorCode::TypeMismatch);
    // Direct encoders report invalid identities before excess capacity. Only
    // oversized inputs need to check later chunks against this sorted block.
    remaining = remaining.subspan(chunk.size());
    if (std::ranges::any_of(
            remaining, [&](std::uint64_t id) { return std::ranges::binary_search(used, id); },
            member))
      return failure(wire::ErrorCode::TypeMismatch);
  }
  if (entries.size() > Capacity)
    return failure(wire::ErrorCode::LimitExceeded);
  return {};
}

/// Check version and alternative-specific invariants for the declared sender.
/// The endpoint owner validates the typed payload separately.
template <class Variant>
[[nodiscard]] std::expected<void, RecordCodecError> validate_record(const Variant& record) {
  constexpr auto sender = std::same_as<Variant, ClientRecord>
                              ? contracts::IntegrationSender::Client
                              : contracts::IntegrationSender::Server;
  return std::visit(
      []<class T>(const T& value) -> std::expected<void, RecordCodecError> {
        constexpr auto invalid = wire::ErrorCode::TypeMismatch;
        if (value.protocol_version != kBrowserProtocolVersion)
          return failure(invalid);
        if constexpr (std::same_as<T, Intent>) {
          if (!value.correlation || !value.endpoint_id)
            return failure(invalid);
          return check_identities<kMaxIntentFields>(value.fields, &IntentField::field_id);
        } else if constexpr (std::same_as<T, Bootstrap>) {
          if (!value.input_epoch || !value.schema_fingerprint[0] || !value.schema_fingerprint[1])
            return failure(invalid);
          return check_identities<kMaxSnapshotCount>(value.snapshots, &SystemSnapshot::system_id);
        } else if constexpr (std::same_as<T, IntentReply>) {
          if (!value.correlation || value.result.has_value() == value.error.has_value())
            return failure(invalid);
        } else if constexpr (std::same_as<T, IntegrationControl>) {
          if (contracts::classify_integration_receipt(value.receipt, sender) !=
              contracts::IntegrationReceiptStatus::Valid)
            return failure(invalid);
        } else if constexpr (std::same_as<T, Interaction> || std::same_as<T, InteractionRejected>) {
          if (!value.endpoint_id)
            return failure(invalid);
        } else {
          static_assert(std::same_as<T, SystemEvent>);
          if (!value.system_id || !value.event_id)
            return failure(invalid);
        }
        return {};
      },
      record);
}

/// Bound an exception message and replace nonprintable or non-ASCII bytes with question marks.
[[nodiscard]] std::string normalized_error_detail(const char* detail) noexcept {
  try {
    const std::string_view source =
        detail == nullptr ? std::string_view{} : std::string_view(detail);
    std::string result;
    result.reserve(std::min(source.size(), kMaxErrorDetailBytes));
    for (const unsigned char byte : source) {
      if (result.size() == kMaxErrorDetailBytes)
        break;
      // Boundary diagnostics are deliberately normalized to printable
      // ASCII. This guarantees valid UTF-8 even for a broken dependency's
      // what() payload while preserving useful ordinary diagnostics.
      result.push_back(byte >= 0x20U && byte <= 0x7eU ? static_cast<char>(byte) : '?');
    }
    if (result.empty())
      result = "application failure";
    return result;
  } catch (...) {
    return "application failure";
  }
}

/// Write a named record within the supplied budget and propagate codec failures.
template <class Record>
[[nodiscard]] std::expected<void, RecordCodecError> encode_record(const Record& record,
                                                                  wire::ByteBuffer& destination,
                                                                  const wire::Limits limits) {
  auto encoded = mmltk::frameworks::serialization::encode(record, destination, limits);
  if (!encoded)
    return failure(encoded.error().code);
  return {};
}

/// Materialize the owned record from one or two segments before semantic checks.
template <class Record>
[[nodiscard]] std::expected<Record, RecordCodecError> decode_record(const wire::ByteSegments bytes,
                                                                    const wire::Limits limits) {
  auto decoded = mmltk::frameworks::serialization::decode<Record>(bytes, limits);
  if (!decoded)
    return failure(decoded.error().code);
  return std::move(*decoded);
}

/// Use the full envelope allowance for bytes and items while bounding recursion independently.
[[nodiscard]] constexpr wire::Limits encoding_limits() noexcept {
  return {
    .max_bytes = kMaxRecordWireBytes,
    .max_items = kMaxRecordWireBytes,
    .max_depth = kMaxIntentValueDepth,
  };
}

/// Limit decode work to the smaller of the actual input length and the envelope allowance.
[[nodiscard]] wire::Limits decoding_limits(const wire::ByteSegments bytes) noexcept {
  const std::size_t size = std::min(bytes.size(), kMaxRecordWireBytes);
  return {.max_bytes = size, .max_items = size, .max_depth = kMaxIntentValueDepth};
}
}  // namespace

std::expected<ClientRecordView, RecordCodecError> decode_client_record_view(
    const wire::ByteSegments bytes) {
  const auto head = bytes.first.empty() ? bytes.second : bytes.first;
  const auto limits = decoding_limits(bytes);
  if (!head.empty() && (std::to_integer<unsigned>(head.front()) >> 5U) == 4U) {
    wire::Reader reader(bytes, limits);
    frameworks::serialization::BorrowedByteRecord<CompactInteraction, &CompactInteraction::value>
        compact;
    std::uint64_t endpoint = 0U;
    if (compact.DecodeCompact(reader)) {
      visit_interaction_opcodes<ApplicationSystems>([&]<class Endpoint>(const auto opcode) {
        if (opcode == compact.Get<&CompactInteraction::opcode>())
          endpoint = Endpoint::stable_id;
      });
    }
    if (!endpoint)
      return std::unexpected(
          RecordCodecError{.code = wire::ErrorCode::TypeMismatch, .compact = true});
    return InteractionView{Interaction{.endpoint_id = endpoint},
                           compact.Get<&CompactInteraction::value>()};
  }
  auto record = decode_record<ClientRecord>(bytes, limits);
  if (!record)
    return std::unexpected(record.error());
  if (auto valid = validate_record(*record); !valid)
    return std::unexpected(valid.error());
  return std::visit(
      []<class T>(T&& value) -> std::expected<ClientRecordView, RecordCodecError> {
        if constexpr (std::same_as<T, Interaction>)
          return failure(wire::ErrorCode::TypeMismatch);
        else
          return std::move(value);
      },
      std::move(*record));
}

std::expected<void, RecordCodecError> encode_client_record(const ClientRecord& record,
                                                           wire::ByteBuffer& destination) {
  if (auto valid = validate_record(record); !valid)
    return valid;
  if (const auto* interaction = std::get_if<Interaction>(&record)) {
    std::optional<std::uint64_t> opcode;
    visit_interaction_opcodes<ApplicationSystems>([&]<class Endpoint>(const auto value) {
      if (interaction->endpoint_id == Endpoint::stable_id)
        opcode = value;
    });
    if (!opcode || interaction->value.size() > kMaxIntentValueBytes)
      return failure(wire::ErrorCode::TypeMismatch);
    /// Borrow the already encoded payload while writing the opcode and byte string into one buffer.
    using CompactWire =
        mmltk::frameworks::serialization::BorrowedByteRecord<CompactInteraction,
                                                             &CompactInteraction::value>;
    destination.resize(CompactWire::EncodedCapacity(interaction->value.size()));
    mmltk::frameworks::serialization::FixedCborEncoder writer(destination);
    const CompactWire compact{CompactInteraction{.opcode = *opcode}, {.first = interaction->value}};
    if (!compact.EncodeCompact(writer))
      return failure(wire::ErrorCode::LimitExceeded);
    destination.resize(writer.size());
    return {};
  }
  return encode_record(record, destination, encoding_limits());
}

std::expected<ClientRecord, RecordCodecError> decode_client_record(const wire::ByteSegments bytes) {
  auto view = decode_client_record_view(bytes);
  if (!view)
    return std::unexpected(view.error());
  return std::visit(
      []<class T>(T&& value) -> ClientRecord {
        if constexpr (std::same_as<T, InteractionView>) {
          const auto payload = value.template Get<&Interaction::value>();
          Interaction owned{.endpoint_id = value.template Get<&Interaction::endpoint_id>()};
          owned.value.reserve(payload.size());
          owned.value.insert(owned.value.end(), payload.first.begin(), payload.first.end());
          owned.value.insert(owned.value.end(), payload.second.begin(), payload.second.end());
          return owned;
        } else
          return std::move(value);
      },
      std::move(*view));
}

std::expected<void, RecordCodecError> encode_server_record(const ServerRecord& record,
                                                           wire::ByteBuffer& destination) {
  if (auto valid = validate_record(record); !valid)
    return valid;
  return encode_record(record, destination, encoding_limits());
}

std::expected<ServerRecord, RecordCodecError> decode_server_record(const wire::ByteSegments bytes) {
  auto record = decode_record<ServerRecord>(bytes, decoding_limits(bytes));
  if (!record)
    return std::unexpected(record.error());
  if (auto valid = validate_record(*record); !valid)
    return std::unexpected(valid.error());
  return std::move(*record);
}

ApplicationErrorRecord map_current_exception() noexcept {
  try {
    throw;
  } catch (const mmltk::controller::contracts::ApplicationError& error) {
    return {.category = error.category(), .detail = normalized_error_detail(error.what())};
  } catch (const std::invalid_argument& error) {
    return {.category = mmltk::controller::contracts::ApplicationErrorCategory::InvalidIntent,
            .detail = normalized_error_detail(error.what())};
  } catch (const std::exception& error) {
    return {.category = mmltk::controller::contracts::ApplicationErrorCategory::Failed,
            .detail = normalized_error_detail(error.what())};
  } catch (...) {
    return {.category = mmltk::controller::contracts::ApplicationErrorCategory::Failed,
            .detail = "unknown application failure"};
  }
}
}  // namespace mmltk::controller::browser
