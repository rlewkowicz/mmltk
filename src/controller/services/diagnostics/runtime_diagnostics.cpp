#include "runtime_diagnostics.h"
#include "common/types/utf8.h"
#include "pch_std.h"

namespace mmltk::controller::services {
namespace {
/// Require one to 96 ASCII letters, digits, dots or underscores.
[[nodiscard]] bool valid_event_name(const std::string_view event) noexcept {
  if (event.empty() || event.size() > 96U)
    return false;
  for (const unsigned char character : event) {
    const bool valid =
        (character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z') ||
        (character >= '0' && character <= '9') || character == '.' || character == '_';
    if (!valid)
      return false;
  }
  return true;
}

/// Check owner, event and participant names and message bounds, allowing selected image and failure
/// details up to 4096 bytes.
[[nodiscard]] bool valid_runtime_fact(const RuntimeDiagnosticFact& fact) noexcept {
  if (contracts::diagnostic_owner_name(fact.owner).empty() || !valid_event_name(fact.event) ||
      (!fact.participant.empty() && !valid_event_name(fact.participant)))
    return false;
  // Image details and retained worker failures use the larger bounded envelope.
  // The final encoder still enforces the unchanged whole-record capacity.
  const bool image_details = fact.owner == contracts::DiagnosticOwner::Explore &&
                             (fact.event == "explore.augmentation.image.prepared" ||
                              fact.event == "explore.card.pixel_samples");
  const bool worker_failure =
      fact.owner == contracts::DiagnosticOwner::Training && fact.event == "training.worker_failed";
  return fact.message.size() <= (image_details || worker_failure ? 4096U : 1024U);
}
/// Wire values used for structured browser telemetry.
namespace wire = mmltk::frameworks::serialization::wire;
class BoundedJsonWriter;

/// Serializes each supported wire alternative into bounded JSON storage.
struct JsonValueVisitor final {
  /// Borrow the destination encoder throughout recursive value traversal.
  BoundedJsonWriter& writer;
  /// Encode an absent wire value as JSON null.
  [[nodiscard]] bool operator()(std::monostate value) const noexcept;
  /// Write a JSON boolean literal.
  [[nodiscard]] bool operator()(bool value) const noexcept;
  /// Encode a signed integer without floating-point conversion.
  [[nodiscard]] bool operator()(std::int64_t value) const noexcept;
  /// Preserve unsigned range when encoding a numeric field.
  [[nodiscard]] bool operator()(std::uint64_t value) const noexcept;
  /// Write finite doubles or null for nonfinite input.
  [[nodiscard]] bool operator()(double value) const noexcept;
  /// Escape text and delimit it as a JSON string.
  [[nodiscard]] bool operator()(const std::string& value) const noexcept;
  /// Represent binary input as an array of unsigned byte values.
  [[nodiscard]] bool operator()(const wire::Value::Bytes& value) const noexcept;
  /// Recursively encode an ordered collection of wire values.
  [[nodiscard]] bool operator()(const wire::Value::Array& value) const noexcept;
  /// Encode named members of a structured telemetry object.
  [[nodiscard]] bool operator()(const wire::Value::Object& value) const noexcept;
};

/// Writes JSON into a fixed caller buffer and reports insufficient capacity without growing
/// storage.
class BoundedJsonWriter final {
public:
  /// Borrow the output span for the encoder’s lifetime.
  explicit BoundedJsonWriter(const std::span<char> destination) noexcept
      : destination_(destination) {}

  /// Wrap reflected observations with a runtime discriminator and monotonic nanosecond timestamp.
  [[nodiscard]] bool runtime_event(const RuntimeDiagnosticFact& fact,
                                   const std::int64_t steady_ns) noexcept {
    return append("{\"kind\":\"gui_runtime\",\"steady_ns\":") && integer(steady_ns) &&
           reflected_fields(fact) && append("}");
  }

  /// Encode telemetry fields while supplying authoritative event kind and name.
  [[nodiscard]] bool browser_event(const std::string_view event,
                                   const wire::Value::Object& fields) noexcept {
    if (!append("{\"event\":\"browser.telemetry\",\"fields\":{")) {
      return false;
    }
    bool wrote_field = false;
    for (const auto& [name, value] : fields) {
      if (name == "kind" || name == "name")
        continue;
      if (!field_prefix(wrote_field) || !string(name) || !append(":") || !wire_value(value)) {
        return false;
      }
      wrote_field = true;
    }
    if (!field_prefix(wrote_field) || !append("\"kind\":\"event\"")) {
      return false;
    }
    wrote_field = true;
    if (!field_prefix(wrote_field) || !append("\"name\":") || !string(event)) {
      return false;
    }
    return append("}}");
  }

  /// Embed previously validated benchmark fields with a name and monotonic timestamp.
  [[nodiscard]] bool benchmark_event(const std::string_view event,
                                     const std::string_view json_fields,
                                     const std::int64_t steady_ns) noexcept {
    return append("{\"kind\":\"benchmark_dataset\",\"steady_ns\":") && integer(steady_ns) &&
           append(",\"name\":") && string(event) && append(",\"fields\":") && append(json_fields) &&
           append("}");
  }

  /// Borrow the populated prefix until its backing buffer changes.
  [[nodiscard]] std::string_view view() const noexcept { return {destination_.data(), size_}; }

private:
  /// Visit declared members and recursively emit nested diagnostic fields.
  template <class Record>
  [[nodiscard]] bool reflected_fields(const Record& record) noexcept {
    bool valid = true;
    mmltk::frameworks::reflection::visit_materialized_members<Record>(
        [&]<class Declaration>(const auto& field) {
          if (!valid)
            return;
          const auto& value = record.*Declaration::pointer;
          /// Unqualified field type used to choose its JSON representation.
          using Value = std::remove_cvref_t<decltype(value)>;
          if constexpr (std::is_arithmetic_v<Value> || std::is_enum_v<Value> ||
                        std::is_same_v<Value, std::string_view> ||
                        std::is_same_v<Value, contracts::DiagnosticTraceId> ||
                        std::is_same_v<Value, contracts::DiagnosticSpanId>) {
            valid = append(",") && string(field.member_name) && append(":");
            if (!valid)
              return;
            if constexpr (std::is_same_v<Value, contracts::DiagnosticOwner>)
              valid = string(contracts::diagnostic_owner_name(value));
            else if constexpr (std::is_same_v<Value, std::string_view>)
              valid = string(value);
            else if constexpr (std::is_enum_v<Value>)
              valid = integer_value(static_cast<std::underlying_type_t<Value>>(value));
            else if constexpr (std::is_same_v<Value, bool>)
              valid = append(value ? "true" : "false");
            else if constexpr (std::is_floating_point_v<Value>)
              valid = floating(value);
            else if constexpr (std::is_integral_v<Value>)
              valid = integer_value(value);
            else
              valid = integer_value(value.value());
          } else {
            valid = reflected_fields(value);
          }
        });
    return valid;
  }

  /// Copy text only when the entire fragment fits.
  [[nodiscard]] bool append(const std::string_view value) noexcept {
    if (value.size() > destination_.size() - size_)
      return false;
    std::copy(value.begin(), value.end(),
              destination_.begin() + static_cast<std::ptrdiff_t>(size_));
    size_ += value.size();
    return true;
  }

  /// Append one byte if storage remains.
  [[nodiscard]] bool character(const char value) noexcept {
    if (size_ == destination_.size())
      return false;
    destination_[size_++] = value;
    return true;
  }

  /// Insert a comma only after an earlier field.
  [[nodiscard]] bool field_prefix(const bool wrote_field) noexcept {
    return !wrote_field || append(",");
  }

  /// Quote and escape valid UTF-8 within the fixed destination, returning false on invalid input or
  /// exhausted space.
  [[nodiscard]] bool string(std::string_view value) noexcept {
    static constexpr char hex[] = "0123456789abcdef";
    if (!character('"'))
      return false;
    while (!value.empty()) {
      const auto length = mmltk::common::types::utf8_prefix_length(value);
      if (length == 0U)
        return false;
      const auto byte = static_cast<unsigned char>(value.front());
      const auto scalar = value.substr(0U, length);
      value.remove_prefix(length);
      if (length > 1U) {
        if (!append(scalar))
          return false;
        continue;
      }
      switch (byte) {
        case '"':
          if (!append("\\\""))
            return false;
          break;
        case '\\':
          if (!append("\\\\"))
            return false;
          break;
        case '\b':
          if (!append("\\b"))
            return false;
          break;
        case '\f':
          if (!append("\\f"))
            return false;
          break;
        case '\n':
          if (!append("\\n"))
            return false;
          break;
        case '\r':
          if (!append("\\r"))
            return false;
          break;
        case '\t':
          if (!append("\\t"))
            return false;
          break;
        default:
          if (byte < 0x20U) {
            if (!append("\\u00") || !character(hex[(byte >> 4U) & 0x0fU]) ||
                !character(hex[byte & 0x0fU])) {
              return false;
            }
          } else if (!character(static_cast<char>(byte))) {
            return false;
          }
          break;
      }
    }
    return character('"');
  }

  /// Format an integer in temporary storage before appending it.
  template <class Integer>
  [[nodiscard]] bool integer_value(const Integer value) noexcept {
    constexpr std::size_t sign_bytes = std::numeric_limits<Integer>::is_signed ? 3U : 2U;
    std::array<char, std::numeric_limits<Integer>::digits10 + sign_bytes> buffer{};
    const auto result = std::to_chars(buffer.data(), buffer.data() + buffer.size(), value);
    // CLEANUP-IGNORE: This scalar-formatting result check appends either integer or floating output; the two encoders have distinct formats and range handling.
    return result.ec == std::errc{} &&
           append({buffer.data(), static_cast<std::size_t>(result.ptr - buffer.data())});
  }

  /// Write a signed 64-bit numeric value.
  [[nodiscard]] bool integer(const std::int64_t value) noexcept { return integer_value(value); }

  /// Write an unsigned 64-bit numeric value.
  [[nodiscard]] bool integer(const std::uint64_t value) noexcept { return integer_value(value); }

  /// Preserve round-trip precision for finite doubles and encode other values as null.
  [[nodiscard]] bool floating(const double value) noexcept {
    if (!std::isfinite(value))
      return append("null");
    std::array<char, 64U> buffer{};
    const auto result =
        std::to_chars(buffer.data(), buffer.data() + buffer.size(), value,
                      std::chars_format::general, std::numeric_limits<double>::max_digits10);
    // CLEANUP-IGNORE: This scalar-formatting result check appends either integer or floating output; the two encoders have distinct formats and range handling.
    return result.ec == std::errc{} &&
           append({buffer.data(), static_cast<std::size_t>(result.ptr - buffer.data())});
  }

  /// Encode wire bytes as decimal elements of a JSON array.
  [[nodiscard]] bool bytes(const wire::Value::Bytes& value) noexcept {
    if (!character('['))
      return false;
    bool wrote_value = false;
    for (const std::byte byte : value) {
      if (!field_prefix(wrote_value) ||
          !integer(static_cast<std::uint64_t>(std::to_integer<unsigned int>(byte)))) {
        return false;
      }
      wrote_value = true;
    }
    return character(']');
  }

  /// Emit nested values in order, stopping on encoding failure.
  [[nodiscard]] bool array(const wire::Value::Array& value) noexcept {
    if (!character('['))
      return false;
    bool wrote_value = false;
    for (const wire::Value& item : value) {
      if (!field_prefix(wrote_value) || !wire_value(item))
        return false;
      wrote_value = true;
    }
    return character(']');
  }

  /// Escape member names and recursively encode their values.
  [[nodiscard]] bool object(const wire::Value::Object& value) noexcept {
    if (!character('{'))
      return false;
    bool wrote_value = false;
    for (const auto& [name, item] : value) {
      if (!field_prefix(wrote_value) || !string(name) || !append(":") || !wire_value(item)) {
        return false;
      }
      wrote_value = true;
    }
    return character('}');
  }

  /// Dispatch the active wire alternative through the bounded visitor.
  [[nodiscard]] bool wire_value(const wire::Value& value) noexcept {
    return std::visit(JsonValueVisitor{*this}, value.storage);
  }

  /// Caller-owned byte span receiving the encoded record.
  std::span<char> destination_;
  /// Number of populated bytes excluding any line ending.
  std::size_t size_ = 0U;
  friend struct JsonValueVisitor;
};

bool JsonValueVisitor::operator()(const std::monostate) const noexcept {
  return writer.append("null");
}

bool JsonValueVisitor::operator()(const bool value) const noexcept {
  return writer.append(value ? "true" : "false");
}

bool JsonValueVisitor::operator()(const std::int64_t value) const noexcept {
  return writer.integer(value);
}

bool JsonValueVisitor::operator()(const std::uint64_t value) const noexcept {
  return writer.integer(value);
}

bool JsonValueVisitor::operator()(const double value) const noexcept {
  return writer.floating(value);
}

bool JsonValueVisitor::operator()(const std::string& value) const noexcept {
  return writer.string(value);
}

bool JsonValueVisitor::operator()(const wire::Value::Bytes& value) const noexcept {
  return writer.bytes(value);
}

bool JsonValueVisitor::operator()(const wire::Value::Array& value) const noexcept {
  return writer.array(value);
}

bool JsonValueVisitor::operator()(const wire::Value::Object& value) const noexcept {
  return writer.object(value);
}

/// Read monotonic nanoseconds for local event timing.
[[nodiscard]] std::int64_t steady_ns() noexcept {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}
}  // namespace

/// Shared producer policy used by all copies of a runtime target.
struct RuntimeDiagnosticTarget::State final {
  /// Capture the weak producer, probe permission and required delivery policy.
  explicit State(DiagnosticsProducer producer_in, const bool probes,
                 RuntimeDiagnosticDelivery delivery) noexcept
      : producer(std::move(producer_in)),
        pixel_probes(probes),
        complete(delivery == RuntimeDiagnosticDelivery::Complete) {}

  /// Notify the writer of a lost required observation.
  void fail_delivery() const noexcept {
    if (complete)
      producer.acquire().fail_delivery();
  }

  /// Convert rejected admission into failure when complete delivery is required.
  void submitted(DiagnosticSubmitResult result) const noexcept {
    if (result != DiagnosticSubmitResult::Accepted)
      fail_delivery();
  }

  /// Query the producer’s live admission state.
  [[nodiscard]] bool enabled() const noexcept { return producer.enabled(); }

  /// Acquire an operation with the configured delivery accounting.
  [[nodiscard]] DiagnosticsProducer::Operation acquire() const noexcept {
    return complete ? producer.acquire_complete() : producer.acquire();
  }

  /// Encode within one record budget after checking enablement and optionally submit through the
  /// reserved final slot.
  template <class Encoder>
  void encode(Encoder encode_record, bool required = false) const noexcept {
    const auto operation = acquire();
    if (!operation.enabled())
      return;
    try {
      std::array<char, DiagnosticsClient::kRecordCapacity> record;
      BoundedJsonWriter writer{record};
      if (!encode_record(writer)) {
        fail_delivery();
        return;
      }
      submitted(required ? operation.submit_terminal_encoded({.json = writer.view()})
                         : operation.submit_encoded({.json = writer.view()}, complete));
    } catch (...) {
      fail_delivery();
    }
  }

  /// Build and validate a fact lazily before timestamping and submission.
  template <class Factory>
  void emit(Factory factory, bool required = false) const noexcept {
    encode(
        [&](BoundedJsonWriter& writer) {
          const auto fact = factory();
          if (!valid_runtime_fact(fact))
            return false;
          return writer.runtime_event(fact, steady_ns());
        },
        required);
  }

  /// Submit an existing observation through the shared validation path.
  void write(const RuntimeDiagnosticFact fact, const bool required = false) const noexcept {
    emit([&] { return fact; }, required);
  }

  /// Validate an entire batch and commit it atomically with one timestamp.
  void write_batch(std::span<const RuntimeDiagnosticFact> facts) const noexcept;
  /// Require a valid event name and an object of structured browser fields.
  void write_browser_event(
      std::string_view event,
      const mmltk::frameworks::serialization::wire::Value& fields) const noexcept;
  /// Require a named single-line JSON object before embedding benchmark data.
  void write_benchmark_trace(std::string_view event, std::string_view json_fields) const noexcept;
  /// Weak application queue capability shared by worker targets.
  DiagnosticsProducer producer;
  /// Explicit permission for costly image observations.
  bool pixel_probes = false;
  /// Rejected records must become delivery failures under this policy.
  bool complete = false;
};

void RuntimeDiagnosticTarget::emit(void* context, FactFactory factory) const noexcept {
  if (state_)
    state_->emit([&] { return factory(context); });
}

void RuntimeDiagnosticTarget::EmitGpuExecution(contracts::DiagnosticOwner owner,
                                               std::string_view participant,
                                               std::uint64_t generation, int device,
                                               std::uint64_t rank,
                                               std::uint64_t count) const noexcept {
  Emit([&] {
    return RuntimeDiagnosticFact{.owner = owner,
                                 .event = "workflow.gpu_execution",
                                 .participant = participant,
                                 .sequence = generation,
                                 .value = rank,
                                 .detail = count,
                                 .device = device};
  });
}

bool RuntimeDiagnosticTarget::valid() const noexcept {
  return state_ && state_->enabled();
}

bool RuntimeDiagnosticTarget::pixel_probes_enabled() const noexcept {
  return valid() && state_->pixel_probes;
}

void RuntimeDiagnosticTarget::write(const RuntimeDiagnosticFact fact) const noexcept {
  if (state_)
    state_->write(fact);
}

void RuntimeDiagnosticTarget::write_batch(
    const std::span<const RuntimeDiagnosticFact> facts) const noexcept {
  if (state_)
    state_->write_batch(facts);
}

void RuntimeDiagnosticTarget::write_required(const RuntimeDiagnosticFact fact) const noexcept {
  if (state_)
    state_->write(fact, true);
}

void RuntimeDiagnosticTarget::write_browser_event(
    const std::string_view event,
    const mmltk::frameworks::serialization::wire::Value& fields) const noexcept {
  if (state_)
    state_->write_browser_event(event, fields);
}

bool RuntimeDiagnosticTarget::benchmark_trace_enabled() const noexcept {
  return valid();
}

void RuntimeDiagnosticTarget::write_benchmark_trace(
    const std::string_view event, const std::string_view json_fields) const noexcept {
  if (state_)
    state_->write_benchmark_trace(event, json_fields);
}

RuntimeDiagnostics::RuntimeDiagnostics(DiagnosticsProducer producer, const bool pixel_probes,
                                       const RuntimeDiagnosticDelivery delivery) {
  if (delivery == RuntimeDiagnosticDelivery::Complete && !producer.supports_complete_delivery())
    throw std::runtime_error("complete diagnostics requires a background writer");
  if (!producer.enabled()) {
    if (delivery == RuntimeDiagnosticDelivery::Complete)
      throw std::runtime_error("complete diagnostics sink initialization failed");
    return;
  }
  try {
    state_ = std::make_shared<RuntimeDiagnosticTarget::State>(std::move(producer), pixel_probes,
                                                              delivery);
  } catch (...) {
    if (delivery == RuntimeDiagnosticDelivery::Complete)
      throw;
  }
}

RuntimeDiagnosticTarget RuntimeDiagnostics::target() noexcept {
  return state_ && state_->enabled() ? RuntimeDiagnosticTarget{state_} : RuntimeDiagnosticTarget{};
}

void RuntimeDiagnosticTarget::State::write_batch(
    const std::span<const RuntimeDiagnosticFact> facts) const noexcept {
  if (facts.empty())
    return;
  const auto operation = acquire();
  if (!operation.enabled())
    return;
  if (facts.size() > DiagnosticsClient::kQueueCapacity) {
    submitted(operation.submit_encoded_batch(facts.size(), nullptr, nullptr, complete));
    return;
  }
  for (const auto& fact : facts) {
    if (!valid_runtime_fact(fact)) {
      fail_delivery();
      return;
    }
  }
  try {
    /// Borrows all batch inputs for direct encoding into queue slots.
    struct BatchContext final {
      /// Ordered observations valid through the synchronous batch operation.
      std::span<const RuntimeDiagnosticFact> facts;
      /// One monotonic timestamp in nanoseconds shared across the batch.
      std::int64_t steady_ns;
    };

    BatchContext context{
      .facts = facts,
      .steady_ns = steady_ns(),
    };
    submitted(operation.submit_encoded_batch(
        facts.size(), &context,
        [](void* const opaque, const std::size_t index, const std::span<char> destination,
           std::size_t& size) noexcept {
          const auto& batch = *static_cast<const BatchContext*>(opaque);
          BoundedJsonWriter writer{destination};
          if (!writer.runtime_event(batch.facts[index], batch.steady_ns))
            return false;
          size = writer.view().size();
          return true;
        },
        complete));
  } catch (...) {
    fail_delivery();
  }
}

void RuntimeDiagnosticTarget::State::write_browser_event(
    const std::string_view event,
    const mmltk::frameworks::serialization::wire::Value& fields) const noexcept {
  encode([&](BoundedJsonWriter& writer) {
    if (!valid_event_name(event))
      return false;
    const auto* const object = std::get_if<wire::Value::Object>(&fields.storage);
    return object && writer.browser_event(event, *object);
  });
}

void RuntimeDiagnosticTarget::State::write_benchmark_trace(
    const std::string_view event, const std::string_view json_fields) const noexcept {
  encode([&](BoundedJsonWriter& writer) {
    if (!valid_event_name(event) || !DiagnosticsProducer::Operation::single_line(json_fields))
      return false;
    const auto parsed = nlohmann::json::parse(json_fields, nullptr, false);
    return !parsed.is_discarded() && parsed.is_object() &&
           writer.benchmark_event(event, json_fields, steady_ns());
  });
}

void RuntimeDiagnostics::write(const RuntimeDiagnosticFact fact) noexcept {
  if (state_)
    state_->write(fact);
}
}  // namespace mmltk::controller::services
