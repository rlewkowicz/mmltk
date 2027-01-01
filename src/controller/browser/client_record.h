#pragma once
#include "frameworks/reflection/reflected_declarations.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <type_traits>
#include <variant>
#include <vector>
#include "mmltk/frameworks/reflection/materializer.h"
#include "controller/contracts/application_boundary.h"
#include "controller/contracts/integration_control.h"
#include "controller/presentation/visual/visual_system_types.h"
#include "frameworks/serialization/serialization.h"

/// Project native operations, state and completed image metadata for the browser.
namespace mmltk::controller::browser {
/// Use shared native policy types when validating browser values.
namespace field_policy = mmltk::frameworks::reflection;
/// Use the same bounded CBOR values and byte segments as native serialization.
namespace wire = mmltk::frameworks::serialization::wire;
/// Protocol generation required on named messages and checked before installing state.
inline constexpr std::uint64_t kBrowserProtocolVersion = 17U;
/// Maximum bytes admitted for one dynamic output value, allocated according to its size.
inline constexpr std::size_t kMaxOutputValueBytes = 8U * 1024U * 1024U;
/// Limit aggregate item count separately from the encoded byte count.
inline constexpr std::size_t kMaxOutputValueItems = kMaxOutputValueBytes;
/// Bound a complete encoded application message, including framing and all nested values.
inline constexpr std::size_t kMaxRecordWireBytes = 32U * 1024U * 1024U;
/// Maximum bytes in one dynamic intent field or a complete compact interaction payload.
inline constexpr std::size_t kMaxIntentValueBytes = 65536U;
/// Limit nested items in an individual intent value before typed materialization.
inline constexpr std::size_t kMaxIntentValueItems = 1024U;
/// Bound CBOR recursion consistently with the shared reader.
inline constexpr std::size_t kMaxIntentValueDepth = 64U;
/// Maximum number of distinct systems admitted in a connection bootstrap.
inline constexpr std::size_t kMaxSnapshotCount = 32U;
/// Bound diagnostic text before encoding a failure for the peer.
inline constexpr std::size_t kMaxErrorDetailBytes = 512U;
/// Maximum number of distinct input fields accepted for one intent.
inline constexpr std::size_t kMaxIntentFields = 64U;
static_assert(kMaxIntentValueDepth == wire::kMaximumNestingDepth);

/// One argument of an intent, matched by stable identity before typed decoding.
struct IntentField final {
  /// Nonzero identity derived from the endpoint and the native member name.
  MMLTK_MINIMUM_VALUE(std::uint64_t{1U}) std::uint64_t field_id = 0U;
  /// Named request projection subject to the field byte and item budgets.
  MMLTK_MAX_BYTES(kMaxIntentValueBytes)
  MMLTK_MAX_ITEMS(kMaxIntentValueItems)
  wire::Value
      value{};  // CLEANUP-IGNORE: Intent fields and System events are separate dynamic-value wire records.
  /// Compare both the binding identity and the encoded argument value.
  bool operator==(const IntentField&) const = default;
};

/// Request one application operation and reserve a correlation for its eventual reply.
struct Intent final {
  /// Protocol version used by the requesting peer.
  std::uint64_t protocol_version = kBrowserProtocolVersion;
  /// Nonzero pending-request key echoed by the response even on failure.
  MMLTK_MINIMUM_VALUE(std::uint64_t{1U}) std::uint64_t correlation = 0U;
  /// Stable identity of the intent method to invoke.
  MMLTK_MINIMUM_VALUE(std::uint64_t{1U}) std::uint64_t endpoint_id = 0U;
  /// Each supplied field must occur once. Parameterless operations require an empty list.
  MMLTK_MAX_ITEMS(kMaxIntentFields) std::vector<IntentField> fields;
  /// Compare complete requests, including field order and correlation.
  bool operator==(const Intent&) const = default;
};

/// Owned one-way input. The sender maps its endpoint to a compact opcode for transport.
struct Interaction final {
  /// Version checked before converting to the compact representation.
  std::uint64_t protocol_version = kBrowserProtocolVersion;
  /// Stable interaction identity recovered from the admitted schema on receipt.
  MMLTK_MINIMUM_VALUE(std::uint64_t{1U}) std::uint64_t endpoint_id = 0U;
  /// Compact bytes retained until the receiver can decode the typed request.
  MMLTK_MAX_BYTES(kMaxIntentValueBytes) wire::ByteBuffer value {};
  /// Compare endpoint and payload as well as the protocol generation.
  bool operator==(const Interaction&) const = default;
};

/// On-wire pair of opcode and payload bytes. Bootstrap establishes the shared schema.
struct CompactInteraction final {
  /// Zero-based position among interactions in canonical endpoint order.
  std::uint64_t opcode = 0U;
  /// Bounded positional request with compact enum and variant discriminants.
  MMLTK_MAX_BYTES(kMaxIntentValueBytes) wire::ByteBuffer value {};
};
MMLTK_REFLECT_FIELDS(CompactInteraction)

// CLEANUP-IGNORE: System snapshots and intent fields are distinct wire records with different byte limits and stable identities.
/// State of one system within a bootstrap or an image metadata projection.
struct SystemSnapshot final {
  /// Nonzero identity of the system whose projection determines the payload type.
  MMLTK_MINIMUM_VALUE(std::uint64_t{1U}) std::uint64_t system_id = 0U;
  /// Projected state under the larger output budget.
  MMLTK_MAX_BYTES(kMaxOutputValueBytes) MMLTK_MAX_ITEMS(kMaxOutputValueItems) wire::Value value {};
  /// Require matching system identity and state.
  bool operator==(const SystemSnapshot&) const = default;
};

/// Bind the displayed frame to the exact retained product before finalizing the image.
/// Firefox transports this data opaquely. The browser UI can draw without a matching
/// logical snapshot arriving over the application connection.
struct WorkspaceImageMetadata final {
  /// Check projection compatibility before interpreting the paired values.
  std::array<std::uint64_t, 2U> schema_fingerprint{};
  /// Frame identity and geometry for this publication.
  VisualFrame frame{};
  /// Image-specific projection of the system that produced the displayed image.
  SystemSnapshot product{};
  /// Original source projection required to interpret an upscaled product.
  std::optional<SystemSnapshot> source{};
};

/// Establish a new peer generation from current system state before accepting its input.
struct Bootstrap final {
  /// Required framing version for the connection.
  std::uint64_t protocol_version = kBrowserProtocolVersion;
  /// Two nonzero schema words checked against the generated client.
  std::array<std::uint64_t, 2U> schema_fingerprint{};
  /// Nonzero peer epoch used to reject stale workspace input.
  std::uint64_t input_epoch = 0U;
  /// Initial system states, with a unique identity for every entry.
  MMLTK_MAX_ITEMS(kMaxSnapshotCount) std::vector<SystemSnapshot> snapshots;
  /// Compare peer generation and schema together with the ordered initial state.
  bool operator==(const Bootstrap&) const = default;
};

/// Application failure that can be delivered through a valid protocol message.
struct ApplicationErrorRecord final {
  /// Machine-readable cause retained independently of the diagnostic text.
  mmltk::controller::contracts::ApplicationErrorCategory category =
      mmltk::controller::contracts::ApplicationErrorCategory::Failed;
  // CLEANUP-IGNORE: Error detail and reply payload apply different wire types despite sharing the envelope byte
  // budget.
  /// Bounded diagnostic. Exception mapping replaces nonprintable bytes before transmission.
  MMLTK_MAX_BYTES(kMaxErrorDetailBytes) std::string detail;
  /// Compare the classification and the visible diagnostic.
  bool operator==(const ApplicationErrorRecord&) const = default;
};

/// Settle an intent with exactly one outcome. The pending request identifies the endpoint.
struct IntentReply final {
  /// Framing version checked before resolving the pending request.
  std::uint64_t protocol_version = kBrowserProtocolVersion;
  /// Request key copied from the originating intent.
  MMLTK_MINIMUM_VALUE(std::uint64_t{1U}) std::uint64_t correlation = 0U;
  /// Projected return value on success. A successful void method returns an empty object.
  MMLTK_MAX_BYTES(kMaxOutputValueBytes)
  MMLTK_MAX_ITEMS(kMaxOutputValueItems) std::optional<wire::Value> result;
  /// Domain error on failure, in which case the result is absent.
  std::optional<ApplicationErrorRecord> error{};
  /// Compare complete outcomes including the request they settle.
  bool operator==(const IntentReply&) const = default;
};

/// Deliver a state transition or observation independently of any outstanding intent.
struct SystemEvent final {
  /// Protocol version of the publishing host.
  std::uint64_t protocol_version = kBrowserProtocolVersion;
  /// Stable identity of the system that published the event.
  MMLTK_MINIMUM_VALUE(std::uint64_t{1U}) std::uint64_t system_id = 0U;
  /// Identity of the annotated alternative within the system event variant.
  MMLTK_MINIMUM_VALUE(std::uint64_t{1U}) std::uint64_t event_id = 0U;
  /// Delivery policy declared by the alternative and checked by the receiver.
  mmltk::controller::contracts::reflection::EventDelivery delivery =
      mmltk::controller::contracts::reflection::EventDelivery::Transient;
  /// Snapshot revision used to coalesce latest-state events.
  std::uint64_t state_revision = 0U;
  /// Typed event data projected into the output representation.
  MMLTK_MAX_BYTES(kMaxOutputValueBytes) MMLTK_MAX_ITEMS(kMaxOutputValueItems) wire::Value value {};
  /// Compare routing, delivery and state revision together with the event value.
  bool operator==(const SystemEvent&) const = default;
};

/// Report refusal of a recognized interaction without consuming an intent correlation.
struct InteractionRejected final {
  /// Compare the rejected endpoint and its error in the same protocol generation.
  bool operator==(const InteractionRejected&) const = default;
  /// Framing version of the rejection notice.
  std::uint64_t protocol_version = kBrowserProtocolVersion;
  /// Interaction endpoint whose owner refused the input.
  std::uint64_t endpoint_id = 0U;
  /// Cause of the refusal for the browser to display.
  ApplicationErrorRecord error{};
};
MMLTK_REFLECT_FIELDS(InteractionRejected)

/// Exchange acceptance-driver receipts after checking command fields and sender direction.
struct IntegrationControl final {
  /// Protocol version shared with the ordinary application records.
  std::uint64_t protocol_version = kBrowserProtocolVersion;
  /// Scenario command or observation admitted by the integration gate.
  contracts::IntegrationControlReceipt receipt{};
  /// Compare the complete receipt and its protocol version.
  bool operator==(const IntegrationControl&) const = default;
};
MMLTK_REFLECT_FIELDS(IntegrationControl)
/// Owning input alternatives after compact opcodes have been resolved.
using ClientRecord = std::variant<Intent, Interaction, IntegrationControl>;
/// Output alternatives accepted by the browser record decoder.
using ServerRecord =
    std::variant<Bootstrap, IntentReply, SystemEvent, InteractionRejected, IntegrationControl>;
MMLTK_REFLECT_FIELDS(IntentField)
MMLTK_REFLECT_FIELDS(Intent)
MMLTK_REFLECT_FIELDS(Interaction)
MMLTK_REFLECT_FIELDS(SystemSnapshot)
MMLTK_REFLECT_FIELDS(WorkspaceImageMetadata)
MMLTK_REFLECT_FIELDS(Bootstrap)
MMLTK_REFLECT_FIELDS(ApplicationErrorRecord)
MMLTK_REFLECT_FIELDS(IntentReply)
MMLTK_REFLECT_FIELDS(SystemEvent)
/// Retain the decoded endpoint while borrowing the compact payload from ingress storage.
using InteractionView =
    mmltk::frameworks::serialization::BorrowedByteRecord<Interaction, &Interaction::value>;
/// Receive-callback projection. Only an interaction can borrow the incoming segments.
using ClientRecordView =
    decltype([]<class... T>(std::type_identity<std::variant<T...>>)
                 -> std::variant<
                     std::conditional_t<std::is_same_v<T, Interaction>, InteractionView, T>...> {
      return {};
    }(std::type_identity<ClientRecord>{}));

/// Framing or semantic failure encountered before application dispatch.
struct RecordCodecError final {
  /// CBOR failure or record validation code.
  wire::ErrorCode code = wire::ErrorCode::MalformedItem;
  /// Identify a failed compact interaction decode so ingress can report a protocol error.
  bool compact = false;
};

/// Validate a client envelope and resolve compact input. A named interaction is invalid.
/// Keep both byte segments alive while consuming the returned interaction view.
[[nodiscard]] std::expected<ClientRecordView, RecordCodecError> decode_client_record_view(
    wire::ByteSegments bytes);
/// Validate an outgoing request and encode interactions as compact pairs.
/// Unknown interaction identities and oversized payloads fail before transmission.
[[nodiscard]] std::expected<void, RecordCodecError> encode_client_record(
    const ClientRecord& record, wire::ByteBuffer& destination);
/// Decode a retained request by copying any borrowed interaction bytes from both segments.
[[nodiscard]] std::expected<ClientRecord, RecordCodecError> decode_client_record(
    wire::ByteSegments bytes);
/// Validate version and record invariants before writing a bounded server envelope.
[[nodiscard]] std::expected<void, RecordCodecError> encode_server_record(
    const ServerRecord& record, wire::ByteBuffer& destination);
/// Read one bounded server envelope and reject incompatible versions or invalid outcomes.
[[nodiscard]] std::expected<ServerRecord, RecordCodecError> decode_server_record(
    wire::ByteSegments bytes);
/// Map the currently handled exception to a bounded diagnostic. Call only inside a handler.
/// Preserve application categories and classify invalid arguments as invalid intents.
[[nodiscard]] ApplicationErrorRecord map_current_exception() noexcept;
}  // namespace mmltk::controller::browser
