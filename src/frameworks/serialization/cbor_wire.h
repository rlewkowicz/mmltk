#pragma once
#include <algorithm>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

/// Read, validate, measure and write bounded CBOR documents. Use definite lengths, minimal
/// integer and length heads, finite floats of the shortest exact width and unique UTF-8 map
/// keys. Preserve map order. Reject tags and simple values other than null and Booleans.
namespace mmltk::frameworks::serialization::wire {
/// Default maximum child depth, with the document root at zero.
inline constexpr std::size_t kMaximumNestingDepth = 64U;
/// Hold an owned binary payload or encoded document.
using ByteBuffer = std::vector<std::byte>;
/// Borrow contiguous bytes for as long as their backing storage remains valid.
using ByteView = std::span<const std::byte>;

/// Present two borrowed spans as one ordered byte stream, including across a ring-buffer wrap.
struct ByteSegments {
  /// Leading bytes, which may contain the entire stream.
  ByteView first{};
  /// Continuation immediately following the last byte of the first span.
  ByteView second{};

  /// Count bytes across both spans.
  [[nodiscard]] constexpr std::size_t size() const noexcept { return first.size() + second.size(); }

  /// Return true when neither span contributes any bytes.
  [[nodiscard]] constexpr bool empty() const noexcept { return size() == 0U; }
};
/// Classify wire format, resource budget and typed projection failures.
enum class ErrorCode : std::uint8_t {
  /// The input ended before the required header or payload was complete.
  UnexpectedEof,
  /// A shorter argument or floating-point encoding preserves the same value.
  NonMinimal,
  /// The item uses an unsupported CBOR major type or simple value.
  InvalidMajorType,
  /// The initial byte selects a reserved argument encoding.
  InvalidAdditionalInfo,
  /// A text payload contains invalid UTF-8.
  InvalidUtf8,
  /// A floating-point value is infinite or NaN.
  InvalidFloat,
  /// The value cannot be represented exactly or the length does not fit the required extent.
  Overflow,
  /// A field constraint or a byte, item, storage or allocation limit rejected the operation.
  LimitExceeded,
  /// The item exceeds the maximum nesting depth.
  DepthExceeded,
  /// The argument requests an indefinite length.
  IndefiniteContainer,
  /// Bytes remain after the root item.
  TrailingData,
  /// The item cannot be interpreted as a valid wire value.
  MalformedItem,
  /// Two entries in the same map have identical key bytes.
  DuplicateKey,
  /// A required field is missing or the key, enum spelling or discriminant is unknown.
  UnknownKey,
  /// The item does not match the expected type or literal.
  TypeMismatch,
};

/// Describe a codec failure with the available input position and field context.
struct Error {
  /// Reason the codec stopped processing the item.
  ErrorCode code = ErrorCode::MalformedItem;
  /// Byte position of the read cursor at failure, or zero when unavailable.
  std::size_t offset = 0U;
  /// Dot-separated enclosing field names, empty when no path is available.
  std::string path;
  /// Compare the failure reason, byte position and field path.
  bool operator==(const Error&) const = default;
};

/// Report a failure while reading or projecting an input value.
using DecodeError = Error;
/// Report an output failure, retaining input context for rejected raw items.
using EncodeError = Error;

/// Own a recursive CBOR value tree. Encoding checks wire constraints such as unique map keys.
class Value {
public:
  /// Store a binary string separately from UTF-8 text.
  using Bytes = ByteBuffer;
  /// Hold array elements in order, allowing a different type at each position.
  using Array = std::vector<Value>;
  /// Preserve map entry order and own each text key alongside its value.
  using Object = std::vector<std::pair<std::string, Value>>;
  /// Represent null with monostate and keep scalar and container alternatives distinct.
  using Storage = std::variant<std::monostate, bool, std::int64_t, std::uint64_t, double,
                               std::string, Bytes, Array, Object>;
  /// Active alternative and its owned payload.
  Storage storage{};
  /// Construct the null value.
  Value() = default;
  /// Deep-copy the entire subtree, including text and byte payloads.
  Value(const Value&) = default;
  /// Transfer the subtree and its owned buffers.
  Value(Value&&) noexcept = default;
  /// Replace this subtree with an independent copy.
  Value& operator=(const Value&) = default;
  /// Replace this subtree by taking ownership of the source payload.
  Value& operator=(Value&&) noexcept = default;
  /// Compare alternatives and contents recursively, including map entry order.
  bool operator==(const Value&) const = default;

  /// Store nonnegative signed inputs as unsigned CBOR integers.
  explicit Value(const std::int64_t value) noexcept
      : storage(value < 0 ? Storage{value} : Storage{static_cast<std::uint64_t>(value)}) {}

  /// Forward a compatible payload directly into its storage alternative.
  template <class T>
    requires(!std::same_as<std::remove_cvref_t<T>, Value> && std::constructible_from<Storage, T>)
  explicit Value(T&& value) : storage(std::forward<T>(value)) {}
};

/// Bound a dynamic field at every nesting level. Both byte and item caps must be positive.
struct DynamicValueLimits final {
  /// Maximum bytes in each text string, byte string or map key.
  std::size_t max_bytes = 0U;
  /// Maximum elements per array or key-value pairs per map.
  std::size_t max_items = 0U;
  /// Greatest allowed descendant depth relative to the field root at zero.
  std::size_t max_depth = 0U;
};

/// Own one scalar or an array of scalars with no recursive container storage.
class FlatValue final {
public:
  /// Initialize the leaf to null.
  FlatValue() = default;
  /// Map the empty variant alternative to CBOR null.
  FlatValue(std::monostate) noexcept;
  /// Preserve a Boolean as a distinct CBOR simple value.
  FlatValue(bool value) noexcept;
  /// Use unsigned storage for nonnegative integers and signed storage for negatives.
  FlatValue(std::int64_t value) noexcept;
  /// Preserve the entire unsigned 64-bit range.
  FlatValue(std::uint64_t value) noexcept;
  /// Keep the supplied double until the encoder checks finiteness and selects a width.
  FlatValue(double value) noexcept;
  /// Copy the leaf and any owned scalar payloads.
  FlatValue(const FlatValue&) = default;
  /// Take ownership of the source leaf and its buffers.
  FlatValue(FlatValue&&) noexcept = default;
  /// Replace the leaf with an independent copy of the source.
  FlatValue& operator=(const FlatValue&) = default;
  /// Replace the leaf by transferring the source storage.
  FlatValue& operator=(FlatValue&&) noexcept = default;
  /// Compare the active alternative, payload and array order.
  bool operator==(const FlatValue&) const = default;
  /// Copy text without checking UTF-8. A zero or insufficient byte cap returns LimitExceeded.
  [[nodiscard]] static std::expected<FlatValue, DecodeError> text(std::string_view value,
                                                                  std::size_t max_bytes);
  /// Copy a binary string or return LimitExceeded if the byte cap is zero or too small.
  [[nodiscard]] static std::expected<FlatValue, DecodeError> bytes(ByteView value,
                                                                   std::size_t max_bytes);
  /// Check the bounds and scalar shape of every element before allocating the array. Nested
  /// arrays return TypeMismatch.
  [[nodiscard]] static std::expected<FlatValue, DecodeError> array(
      std::span<const FlatValue> values, DynamicValueLimits limits);
  /// Copy a bounded scalar or scalar array, rejecting nonfinite floats, objects and nested
  /// arrays.
  [[nodiscard]] static std::expected<FlatValue, DecodeError> from_value(const Value& value,
                                                                        DynamicValueLimits limits);

  /// Pass a const reference to the stored scalar or array to the visitor and return its result.
  template <class Visitor>
  decltype(auto) visit(Visitor&& visitor) const& {
    return std::visit(std::forward<Visitor>(visitor), storage);
  }

  /// Forward the active payload as an rvalue so the visitor can take its storage.
  template <class Visitor>
  decltype(auto) visit(Visitor&& visitor) && {
    return std::visit(std::forward<Visitor>(visitor), std::move(storage));
  }

private:
  /// Restrict array elements to null, Booleans, numbers, text and binary strings.
  using Scalar = std::variant<std::monostate, bool, std::int64_t, std::uint64_t, double,
                              std::string, ByteBuffer>;
  /// Own an ordered sequence of scalar alternatives.
  using Array = std::vector<Scalar>;
  /// Store a scalar directly or a single array of scalars.
  using Storage = std::variant<std::monostate, bool, std::int64_t, std::uint64_t, double,
                               std::string, ByteBuffer, Array>;
  /// Enforce a positive byte limit before copying borrowed text or binary data.
  template <class View>
  [[nodiscard]] static std::expected<FlatValue, DecodeError> copy_bounded(View value,
                                                                          std::size_t max_bytes);
  /// Take ownership of a text payload after size admission.
  FlatValue(std::string value);
  /// Take ownership of an admitted binary payload.
  FlatValue(ByteBuffer value);

  /// Adopt an already assembled scalar or array without another copy.
  explicit FlatValue(Storage value) : storage(std::move(value)) {}

  /// Current leaf payload, initially null.
  Storage storage{};
  friend class Reader;
  friend bool dynamic_value_within_limits(const FlatValue& value,
                                          DynamicValueLimits limits) noexcept;
};

/// Check the size and depth of all descendants, including byte limits on map keys. Wire
/// validity is checked separately.
[[nodiscard]] bool dynamic_value_within_limits(const Value& value,
                                               DynamicValueLimits limits) noexcept;
/// Check a scalar or flat array against both positive caps and the allowed child depth.
[[nodiscard]] bool dynamic_value_within_limits(const FlatValue& value,
                                               DynamicValueLimits limits) noexcept;

/// Substitute encoded items for one array during measurement and writing without adding a raw
/// alternative to Value.
struct RawArrayItems {
  /// Identify the array by address in the borrowed tree. Null disables substitution.
  const Value::Array* target = nullptr;
  /// Borrow the replacement documents and backing bytes for the entire encoding operation.
  std::span<const ByteSegments> items{};
};

/// Define the two map entries that pair a variant discriminator with its value.
struct VariantEnvelope final {
  /// Name the field carrying the variant discriminator.
  static constexpr std::string_view kind_key = "kind";
  /// Name the field containing the selected alternative.
  static constexpr std::string_view payload_key = "payload";
  /// Required pair count for a complete variant envelope.
  static constexpr std::size_t field_count = 2U;
};
/// Identify the storage a decoder requests before materializing a payload.
enum class AllocationKind : std::uint8_t {
  /// UTF-8 string storage, including map keys.
  Text,
  /// Binary string storage.
  Bytes,
  /// Slots for array elements.
  Sequence,
  /// Slots for map entries.
  Object
};

/// Borrow one enclosing field and its available variant context during decoding.
struct DecodePathElement {
  /// Field name used to select its declaration limits.
  std::string_view name;
  /// Previously decoded text discriminator for the enclosing object, empty if unavailable.
  std::string_view object_kind;
};

/// Describe a prospective allocation to the policy for the duration of one callback.
struct AllocationRequest {
  /// Borrow the current field chain from outermost to innermost.
  std::span<const DecodePathElement> path;
  /// Requested storage category, which determines the unit of size.
  AllocationKind kind{};
  /// Number of string bytes, array elements or map pairs requested.
  std::size_t size = 0U;
};

/// Optionally veto materialization based on the active field path and requested size.
struct AllocationPolicy {
  /// Borrow caller state for the lifetime of the decoder's policy calls.
  const void* context = nullptr;
  /// Return false to report LimitExceeded. A null callback permits all requests within wire
  /// limits.
  bool (*allows)(const void*, const AllocationRequest&) noexcept = nullptr;
};

/// Limit one wire operation across the whole document, including container heads and keys.
struct Limits {
  /// Maximum total encoded bytes, counting any prefix already in an append destination.
  std::size_t max_bytes = 0U;
  /// Maximum items, counting each container, key and value separately.
  std::size_t max_items = 0U;
  /// Greatest permitted depth with the root at zero.
  std::size_t max_depth = kMaximumNestingDepth;
  /// Optional admission check before allocating decoded payloads.
  AllocationPolicy allocation_policy{};
};

/// Lend mutable workspace for allocation-free duplicate detection across nested maps.
struct StructuralValidationScratch final {
  /// Provide at least max_items slots. Zero marks an empty slot and other values are one-based
  /// key offsets.
  std::span<std::uint32_t> key_offsets{};
};

/// Return the shortest CBOR head length in bytes, including the initial byte.
[[nodiscard]] constexpr std::size_t head_size(const std::uint64_t value) noexcept {
  return value < 24U            ? 1U
         : value <= 0xffU       ? 2U
         : value <= 0xffffU     ? 3U
         : value <= 0xffffffffU ? 5U
                                : 9U;
}

/// Split a signed integer into the unsigned parts needed for its CBOR head.
struct SignedIntegerEncoding final {
  /// Major type zero for a nonnegative integer or one for a negative integer.
  std::uint8_t major;
  /// Unsigned magnitude for major zero or the magnitude minus one for major one.
  std::uint64_t argument;
};

/// Map a signed value to its CBOR head arguments, including the minimum signed integer.
[[nodiscard]] constexpr SignedIntegerEncoding signed_integer_encoding(std::int64_t value) noexcept {
  return value >= 0 ? SignedIntegerEncoding{0U, static_cast<std::uint64_t>(value)}
                    : SignedIntegerEncoding{1U, static_cast<std::uint64_t>(-(value + 1))};
}
/// Count payload bytes for each supported IEEE floating-point representation.
enum class CanonicalFloatWidth : std::uint8_t {
  /// Two-byte binary16 payload.
  Half = 2U,
  /// Four-byte binary32 payload.
  Single = 4U,
  /// Eight-byte binary64 payload.
  Double = 8U,
};

/// Pair the shortest exact floating-point width with its wire payload.
struct CanonicalFloatEncoding final {
  /// Payload width excluding the initial CBOR byte.
  CanonicalFloatWidth width = CanonicalFloatWidth::Double;
  /// Low-order payload bits to emit most significant byte first.
  std::uint64_t bits = 0U;
};

/// Choose the narrowest exact representation shared by the encoders. Nonfinite inputs return
/// InvalidFloat.
[[nodiscard]] std::expected<CanonicalFloatEncoding, ErrorCode> canonical_float_encoding(
    double value) noexcept;

/// Decode from borrowed spans using a shared cursor and item budget. Item reads take a
/// zero-based depth and may advance the cursor on failure.
class Reader {
public:
  /// Pop one field on scope exit. Release nested scopes in reverse order while the reader
  /// lives.
  class PathScope final {
  public:
    /// Construct an inactive guard with no field to pop.
    PathScope() = default;
    /// Prevent a second guard from owning the same pop.
    PathScope(const PathScope&) = delete;
    /// Keep responsibility for a field exclusive to one guard.
    PathScope& operator=(const PathScope&) = delete;

    /// Transfer the pending pop and leave the source inactive.
    PathScope(PathScope&& other) noexcept : reader_(std::exchange(other.reader_, nullptr)) {}

    /// Release the current field before taking over the source guard.
    PathScope& operator=(PathScope&& other) noexcept {
      if (this != &other) {
        release();
        reader_ = std::exchange(other.reader_, nullptr);
      }
      return *this;
    }

    /// Remove the active field from its reader's path.
    ~PathScope() { release(); }

  private:
    /// Attach to a reader immediately after it pushes a field.
    explicit PathScope(Reader& reader) noexcept : reader_(&reader) {}

    /// Pop once and detach so further releases have no effect.
    void release() noexcept;
    /// Borrow the reader whose last field must be popped, or null while inactive.
    Reader* reader_ = nullptr;
    friend class Reader;
  };

  /// Start at byte zero with a copy of the limits. Keep the input, policy state and supplied
  /// scratch alive through decoding.
  Reader(ByteSegments bytes, Limits limits, StructuralValidationScratch scratch = {}) noexcept;
  /// Consume one recursive root value and reject trailing bytes.
  [[nodiscard]] std::expected<Value, DecodeError> read();
  /// Consume exactly one scalar or scalar array as the document root.
  [[nodiscard]] std::expected<FlatValue, DecodeError> read_flat();
  /// Read one scalar at the supplied depth. A container returns TypeMismatch.
  [[nodiscard]] std::expected<FlatValue, DecodeError> read_scalar_item(std::size_t depth);
  /// Consume one complete subtree, leaving later siblings unread.
  [[nodiscard]] std::expected<Value, DecodeError> read_value_item(std::size_t depth);
  /// Read a scalar or one array of scalars under the remaining item and allocation limits.
  [[nodiscard]] std::expected<FlatValue, DecodeError> read_flat_item(std::size_t depth);
  /// Consume the array head, check allocation and item limits, and return the element count.
  [[nodiscard]] std::expected<std::size_t, DecodeError> begin_array_item(std::size_t depth);
  /// Consume a byte string without copying. The returned spans borrow the original input.
  [[nodiscard]] std::expected<ByteSegments, DecodeError> borrow_bytes_item(std::size_t depth);
  /// Consume the map head and return the pair count after checking room for keys and values.
  [[nodiscard]] std::expected<std::size_t, DecodeError> begin_object_item(std::size_t depth);
  /// Read an owned UTF-8 key. The enclosing map decoder checks uniqueness.
  [[nodiscard]] std::expected<std::string, DecodeError> read_object_key(std::size_t depth);
  /// Match a text item byte-for-byte without copying it. Return the first matching choice index
  /// or UnknownKey.
  [[nodiscard]] std::expected<std::size_t, DecodeError> read_text_choice(
      std::size_t depth, std::span<const std::string_view> choices);
  /// Consume an exact text literal, returning TypeMismatch for a different type, length or
  /// spelling.
  [[nodiscard]] std::expected<void, DecodeError> expect_text_item(std::size_t depth,
                                                                  std::string_view expected);
  /// Push a field for errors and allocation checks. Keep the reader and field name alive until
  /// the guard releases it.
  [[nodiscard]] PathScope enter_path(std::string_view name);
  /// Report TrailingData unless the cursor has reached the end of both spans.
  [[nodiscard]] std::expected<void, DecodeError> finish();
  /// Peek for CBOR null without charging an item. Report oversized or exhausted input.
  [[nodiscard]] std::expected<bool, DecodeError> next_is_null() const;
  /// Fill an empty error path from the current field chain, preserving the code and offset.
  [[nodiscard]] DecodeError contextualize(DecodeError error) const;

  /// Return the next byte position relative to the start of the combined input.
  [[nodiscard]] std::size_t offset() const noexcept { return offset_; }

  /// Return the number of items charged to the budget, including keys and container heads.
  [[nodiscard]] std::size_t items_read() const noexcept { return items_; }

private:
  /// Separate the initial byte from its type and argument selector.
  struct ItemHead {
    /// Unmodified first byte, used to identify simple values and floating-point widths.
    std::uint8_t initial = 0U;
    /// High three bits selecting the CBOR major type.
    std::uint8_t major = 0U;
    /// Low five bits carrying an immediate argument or indicating its encoded width.
    std::uint8_t additional = 0U;
  };

  /// Locate a contiguous map key for duplicate checks without owning its text.
  struct TextRange {
    /// Byte offset of the key's initial byte.
    std::size_t item_offset = 0U;
    /// Byte offset of the first UTF-8 payload byte.
    std::size_t data_offset = 0U;
    /// Key length in bytes excluding the CBOR head.
    std::size_t size = 0U;
  };

  /// Inspect the current byte across span boundaries or report UnexpectedEof.
  [[nodiscard]] std::expected<std::byte, DecodeError> peek_byte() const;
  /// Consume one byte, leaving the cursor unchanged on exhaustion.
  [[nodiscard]] std::expected<std::byte, DecodeError> byte();
  /// Decode an immediate or extended integer argument, rejecting indefinite, reserved and
  /// nonminimal forms.
  [[nodiscard]] std::expected<std::uint64_t, DecodeError> argument(std::uint8_t additional);
  /// Consume up to eight bytes in network order or report a truncated argument.
  [[nodiscard]] std::expected<std::uint64_t, DecodeError> big_endian(std::size_t byte_count);
  /// Borrow the next payload only if it fits both remaining input and byte budget.
  [[nodiscard]] std::expected<ByteSegments, DecodeError> validated_payload_ranges(
      std::size_t count) const;
  /// Decode a canonical length and report Overflow if it exceeds the native size range.
  [[nodiscard]] std::expected<std::size_t, DecodeError> size_argument(std::uint8_t additional);
  /// Slice a previously bounds-checked payload across both spans without advancing.
  [[nodiscard]] ByteSegments payload_ranges(std::size_t count) const noexcept;
  /// Copy the next count bytes into owned storage after checking input and budget.
  [[nodiscard]] std::expected<ByteBuffer, DecodeError> bytes(std::size_t count);
  /// Consult the optional allocation policy with the active path and requested count.
  [[nodiscard]] bool allocation_allowed(AllocationKind kind, std::size_t size) const noexcept;
  /// Check input size and depth, charge one item and consume its initial byte.
  [[nodiscard]] std::expected<ItemHead, DecodeError> item_head(std::size_t depth);
  /// Borrow a definite string payload of the expected major type for direct byte access.
  [[nodiscard]] std::expected<ByteSegments, DecodeError> borrow_string_item(std::size_t depth,
                                                                            std::uint8_t major);
  /// Validate a contiguous UTF-8 key and retain only its byte positions and length.
  [[nodiscard]] std::expected<TextRange, DecodeError> read_structural_object_key(std::size_t depth);
  /// Record a key offset in the map's scratch table, comparing bytes on collisions and
  /// rejecting duplicates.
  [[nodiscard]] std::expected<void, DecodeError> insert_structural_object_key(
      TextRange key, std::span<std::uint32_t> table);
  /// Check one contiguous document without building a tree. Require a scratch slot per allowed
  /// item and input shorter than UINT32_MAX bytes.
  [[nodiscard]] std::expected<void, DecodeError> validate_structural();

  /// Apply the selected root decoder at depth zero and require complete input consumption.
  template <class T>
  [[nodiscard]] std::expected<T, DecodeError> read_document(
      std::expected<T, DecodeError> (Reader::*read_root)(std::size_t)) {
    if (input_.size() > limits_.max_bytes)
      return std::unexpected(error(ErrorCode::LimitExceeded));
    auto result = (this->*read_root)(0U);
    if (!result)
      return std::unexpected(result.error());
    auto completed = finish();
    return completed ? std::expected<T, DecodeError>(std::move(*result))
                     : std::unexpected(completed.error());
  }

  /// Decode a scalar after its head, optionally applying allocation policy. Structural mode
  /// validates contiguous strings in place.
  [[nodiscard]] std::expected<FlatValue, DecodeError> read_flat_scalar(ItemHead head,
                                                                       bool apply_allocation_policy,
                                                                       bool materialize = true);
  /// Check the expected container type, definite count, allocation policy and minimum child
  /// item budget.
  [[nodiscard]] std::expected<std::size_t, DecodeError> begin_container_item(
      std::size_t depth, std::uint8_t expected_major, AllocationKind allocation_kind);
  /// Walk a subtree, building owned values or checking contiguous input with caller-provided
  /// key scratch.
  [[nodiscard]] std::expected<Value, DecodeError> read_item(std::size_t depth,
                                                            bool apply_allocation_policy = true,
                                                            bool materialize = true);
  /// Copy a text payload and report InvalidUtf8 if its consumed bytes are malformed.
  [[nodiscard]] std::expected<std::string, DecodeError> text(std::size_t count);
  /// Snapshot a failure with the current byte cursor and dot-separated field path.
  [[nodiscard]] DecodeError error(ErrorCode code) const;
  /// Borrow the two consecutive portions of the encoded stream.
  ByteSegments input_{};
  /// Wire budgets and allocation policy captured at construction.
  Limits limits_{};
  /// Borrowed map-key tables used only during structural validation.
  StructuralValidationScratch structural_scratch_{};
  /// First free scratch slot after the active nested map tables.
  std::size_t structural_scratch_cursor_ = 0U;
  /// Number of bytes consumed across both input spans.
  std::size_t offset_ = 0U;
  /// Number of item heads charged against the document limit.
  std::size_t items_ = 0U;
  /// Enclosing fields available to diagnostics and allocation policy callbacks.
  std::vector<DecodePathElement> path_;
  friend std::expected<void, DecodeError> validate_raw_item_structural(
      ByteView bytes, Limits limits, StructuralValidationScratch scratch);
};
class ProjectionEncoder;
class CountingEncoder;

/// Emit or measure bounded CBOR using the same item, byte and depth checks for each
/// destination.
class Writer {
public:
  /// Append to a borrowed buffer. Keep any replacement array and raw bytes stable and separate
  /// from the destination.
  explicit Writer(ByteBuffer& destination, Limits limits, RawArrayItems raw_array = {}) noexcept
      : dynamic_destination_(&destination), limits_(limits), raw_array_(raw_array) {}

  /// Append one root value. On a reported error restore the previous output length and item
  /// count.
  [[nodiscard]] std::expected<void, EncodeError> write(const Value& value);
  /// Validate and append one complete raw document stored separately from the destination. Undo
  /// a partial append on error.
  [[nodiscard]] std::expected<void, EncodeError> append_raw_item(ByteSegments item);
  /// Return the total output size in bytes, including any preexisting buffer contents.
  [[nodiscard]] std::size_t bytes_written() const noexcept;

private:
  /// Borrow a fixed output span and start writing at its first byte.
  explicit Writer(std::span<std::byte> destination, Limits limits,
                  RawArrayItems raw_array = {}) noexcept
      : fixed_destination_(destination), limits_(limits), raw_array_(raw_array) {}

  /// Count encoded bytes under the supplied limits without storing output.
  explicit Writer(Limits limits, RawArrayItems raw_array) noexcept
      : limits_(limits), raw_array_(raw_array), count_only_(true) {}

  friend std::expected<std::size_t, EncodeError> encode(const Value&, std::span<std::byte>, Limits);
  friend class ProjectionEncoder;
  friend class CountingEncoder;
  /// Read the current buffer size or the logical byte count for fixed and counting modes.
  [[nodiscard]] std::size_t destination_size() const noexcept;
  /// Restore a previous logical length. Bytes beyond it in a fixed span remain unspecified.
  void truncate(std::size_t size) noexcept;
  /// Append or count the entire span, returning LimitExceeded for insufficient capacity or
  /// budget.
  [[nodiscard]] std::expected<void, EncodeError> append(ByteView bytes);
  /// Encode a major type and argument using the shortest permitted head.
  [[nodiscard]] std::expected<void, EncodeError> head(std::uint8_t major, std::uint64_t argument);
  /// Append one byte under the same capacity checks as a larger payload.
  [[nodiscard]] std::expected<void, EncodeError> put(std::byte value);
  /// Validate a raw item under the remaining depth and item budgets before appending both
  /// spans.
  [[nodiscard]] std::expected<void, EncodeError> append_raw_item(ByteSegments item,
                                                                 std::size_t depth);
  /// Validate the source spelling as UTF-8 and emit a text head for the supplied payload byte
  /// count.
  [[nodiscard]] std::expected<void, EncodeError> write_text_head(std::string_view spelling,
                                                                 std::size_t size);
  /// Write a UTF-8 string with its definite byte length.
  [[nodiscard]] std::expected<void, EncodeError> write_text_body(std::string_view text);
  /// Charge one item after confirming the nesting depth and remaining capacity.
  [[nodiscard]] std::expected<void, EncodeError> begin_item(std::size_t depth);
  /// Check room for each array element and emit the definite-length head.
  [[nodiscard]] std::expected<void, EncodeError> write_array_body(std::size_t size);
  /// Check room for both items in every pair and reject repeated keys when fields are supplied.
  [[nodiscard]] std::expected<void, EncodeError> write_object_body(
      std::size_t size, const Value::Object* fields = nullptr);
  /// Emit the single CBOR null byte.
  [[nodiscard]] std::expected<void, EncodeError> write_body(std::monostate);
  /// Emit the CBOR simple value for true or false.
  [[nodiscard]] std::expected<void, EncodeError> write_body(bool value);
  /// Emit the shortest signed integer head using the major type selected by the sign.
  [[nodiscard]] std::expected<void, EncodeError> write_body(std::int64_t value);
  /// Emit an unsigned integer as a minimal major-zero head.
  [[nodiscard]] std::expected<void, EncodeError> write_body(std::uint64_t value);
  /// Write the shortest exact finite float or report InvalidFloat.
  [[nodiscard]] std::expected<void, EncodeError> write_body(double value);
  /// Encode text with UTF-8 validation and a definite byte count.
  [[nodiscard]] std::expected<void, EncodeError> write_body(std::string_view value);
  /// Prefix the binary payload with its byte-string head.
  [[nodiscard]] std::expected<void, EncodeError> write_body(ByteView value);

  /// Charge one item at the requested depth before encoding its scalar payload.
  template <class T>
  [[nodiscard]] std::expected<void, EncodeError> write_scalar(const T& value, std::size_t depth) {
    auto begun = begin_item(depth);
    return begun ? write_body(value) : begun;
  }

  /// Increase the measured length by a known number of bytes within the wire limit.
  [[nodiscard]] std::expected<void, EncodeError> count_payload(std::size_t size);
  /// Measure a binary item from its byte count without requiring payload storage.
  [[nodiscard]] std::expected<void, EncodeError> count_bytes(std::size_t size, std::size_t depth);
  /// Validate the source text and count the head and payload using its normalized byte length.
  [[nodiscard]] std::expected<void, EncodeError> count_text(std::string_view spelling,
                                                            std::size_t size, std::size_t depth);
  /// Encode a subtree in storage order, applying raw substitutions only at the selected array
  /// address.
  [[nodiscard]] std::expected<void, EncodeError> write_item(const Value& value, std::size_t depth);
  /// Borrow the growable destination when appending directly to a buffer.
  ByteBuffer* dynamic_destination_ = nullptr;
  /// Borrow the caller's writable region for fixed-capacity output.
  std::span<std::byte> fixed_destination_{};
  /// Logical byte count for fixed-capacity output or measurement.
  std::size_t fixed_size_ = 0U;
  /// Document limits shared by the entire write traversal.
  Limits limits_{};
  /// Borrowed array identity and encoded replacement elements for this operation.
  RawArrayItems raw_array_{};
  /// Cumulative item count, including all items inside raw replacements.
  std::size_t items_ = 0U;
  /// When true, advance the measured size without storing bytes.
  bool count_only_ = false;
};

/// Stream a reflected traversal to a buffer or byte counter. After a wire error, skip output
/// while field validation continues.
class ProjectionEncoder {
public:
  /// Append projected items to the caller's buffer under the given document limits.
  explicit ProjectionEncoder(ByteBuffer& destination, Limits limits) noexcept
      : writer_(destination, limits) {}

  /// Return whether projection measures output without storing it.
  [[nodiscard]] bool counting() const noexcept { return writer_.count_only_; }

  /// Run a field projection under the tighter of inherited and nonzero local limits. A field
  /// violation turns an otherwise successful result into LimitExceeded.
  template <class F>
  auto bounded_field(std::size_t max_bytes, std::size_t max_items, std::size_t depth, F&& project) {
    /// Restore the enclosing field limits whenever the projection scope ends.
    struct Restore final {
      /// Reference the encoder's active field limits.
      DynamicValueLimits& target;
      /// Capture the enclosing limits before applying local constraints.
      DynamicValueLimits saved;

      /// Restore the enclosing budget on normal or exceptional exit.
      ~Restore() { target = saved; }
    } restore{field_limits_, field_limits_};

    if (max_bytes)
      field_limits_.max_bytes = std::min(max_bytes, field_limits_.max_bytes);
    if (max_items)
      field_limits_.max_items = std::min(max_items, field_limits_.max_items);
    if (max_bytes || max_items)
      field_limits_.max_depth = std::min(field_limits_.max_depth, depth + kMaximumNestingDepth);
    auto result = project();
    if (result && field_refused_) {
      field_refused_ = false;
      return decltype(result)(
          std::unexpected(EncodeError{.code = ErrorCode::LimitExceeded, .offset = 0U, .path = {}}));
    }
    return result;
  }

  /// Check depth and any string or binary size bound even when a prior wire error prevents
  /// output.
  template <class T>
  void scalar(const T& value, std::size_t depth) {
    field_refused_ |= depth > field_limits_.max_depth;
    if constexpr (std::convertible_to<const T&, std::string_view>)
      field_refused_ |= std::string_view(value).size() > field_limits_.max_bytes;
    else if constexpr (std::convertible_to<const T&, ByteView>)
      field_refused_ |= ByteView(value).size() > field_limits_.max_bytes;
    if (!failure_)
      accept(writer_.write_scalar(value, depth));
  }

  /// Check a dynamic subtree against the field limits at its insertion depth and forward it to
  /// the writer.
  void value(const Value& value, std::size_t depth);
  /// Project an array head for the indicated element count. The caller supplies its children.
  void array(std::size_t size, std::size_t depth);
  /// Project a map head for the indicated pair count. The caller supplies each key and value.
  void object(std::size_t size, std::size_t depth);
  /// Project a Linux path with repeated slashes collapsed. Supply the byte length after
  /// normalization.
  void text(std::string_view spelling, std::size_t normalized_size, std::size_t depth);
  /// Return the total byte count or the retained wire error. Check field projection results
  /// separately.
  [[nodiscard]] std::expected<std::size_t, EncodeError> finish() const;

protected:
  /// Start a counting traversal, optionally substituting raw array elements.
  explicit ProjectionEncoder(Limits limits, RawArrayItems raw_array = {}) noexcept
      : writer_(limits, raw_array) {}

  /// Retain a failed write so later projections can skip output.
  void accept(std::expected<void, EncodeError> result);
  /// Share wire encoding and size accounting across projection modes.
  Writer writer_;
  /// Pending wire failure reported by finish.
  std::optional<EncodeError> failure_;
  /// Tightest active field bounds, with depth expressed relative to the document root.
  DynamicValueLimits field_limits_{std::numeric_limits<std::size_t>::max(),
                                   std::numeric_limits<std::size_t>::max(),
                                   std::numeric_limits<std::size_t>::max()};
  /// Remember a field limit violation until the enclosing projection can report it.
  bool field_refused_ = false;

private:
  /// Record any field bound violation and return whether the writer admitted the container
  /// head.
  [[nodiscard]] bool begin_container(std::size_t size, std::size_t depth);
};

/// Measure encoded output under the same rules as writing, without an output buffer.
class CountingEncoder final : public ProjectionEncoder {
public:
  /// Capture document limits and borrow optional raw replacements for measurement.
  explicit CountingEncoder(Limits limits, RawArrayItems raw_array = {}) noexcept
      : ProjectionEncoder(limits, raw_array) {}

  /// Return the size in bytes of one complete document using a fresh budget on every call.
  [[nodiscard]] std::expected<std::size_t, EncodeError> measure(const Value& value);
  /// Account for a binary item from its length alone at the supplied depth.
  void bytes(std::size_t size, std::size_t depth);
};

/// Decode exactly one bounded CBOR document from consecutive spans into an owned tree.
[[nodiscard]] std::expected<Value, DecodeError> decode(ByteSegments bytes, Limits limits);
/// Measure and encode one document, replacing the destination only after measurement succeeds.
[[nodiscard]] std::expected<void, EncodeError> encode(const Value& value, ByteBuffer& destination,
                                                      Limits limits);
/// Encode with one array replaced by borrowed raw items. Keep their bytes separate from the
/// destination through measurement and writing.
[[nodiscard]] std::expected<void, EncodeError> encode(const Value& value, RawArrayItems raw_array,
                                                      ByteBuffer& destination, Limits limits);
/// Measure before writing into the borrowed span. Return the byte count or LimitExceeded if the
/// document cannot fit.
[[nodiscard]] std::expected<std::size_t, EncodeError> encode(const Value& value,
                                                             std::span<std::byte> destination,
                                                             Limits limits);
/// Decode and discard one complete item, applying the same allocation policy and limits as
/// ordinary decoding.
[[nodiscard]] std::expected<void, DecodeError> validate_raw_item(ByteSegments bytes, Limits limits);
/// Validate one contiguous item without allocations or policy callbacks. Supply at least
/// max_items scratch slots and fewer than UINT32_MAX input bytes.
[[nodiscard]] std::expected<void, DecodeError> validate_raw_item_structural(
    ByteView bytes, Limits limits, StructuralValidationScratch scratch);
}  // namespace mmltk::frameworks::serialization::wire
