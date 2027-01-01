#pragma once
#include "frameworks/reflection/record_projection.h"
#include "frameworks/reflection/reflected_declarations.h"
#include <cstdint>
#include <cstddef>
#include <concepts>
#include <type_traits>
#include <meta>
#include <limits>
#include <optional>
#include <string>

namespace mmltk::controller::contracts {
/// Return true only when MMLTK_RUN_WORKSPACE_WAYLAND_INTEGRATION equals 1.
[[nodiscard]] bool workspace_integration_requested() noexcept;

/// Reflected sender and payload requirements for commands exchanged with the installed acceptance
/// driver. Receipts are confined to explicit integration runs.
struct IntegrationCommandDirection final {
  /// True for commands originating on the server, false for client reports.
  bool server;
  /// Whether this command requires a nonzero read generation.
  bool read_generation = false;
  /// Whether this command may identify a compiled item by index.
  bool compiled_index = false;
};
/// Acceptance-only coordination between the native host and scripted browser. Receipts stay
/// separate from product state and diagnostics.
enum class IntegrationControlKind : std::uint8_t {
  /// Instruct the browser driver to advance the scenario.
  Advance[[= IntegrationCommandDirection{true}]],
  /// Report that the client reached a settled state.
  Settled[[= IntegrationCommandDirection{false}]],
  /// Report a driver failure with its caller line and optional detail.
  Failed[[= IntegrationCommandDirection{false}]],
  /// Update the server's progress and deadline classification.
  Progress[[= IntegrationCommandDirection{false}]],
  /// Notify the server that the client entered the pressure exercise.
  PressureEntered[[= IntegrationCommandDirection{false}]],
  /// Ask the server to arm the capacity check.
  CapacityArmRequested[[= IntegrationCommandDirection{false}]],
  /// Confirm that the capacity check is armed.
  CapacityArmed[[= IntegrationCommandDirection{true}]],
  /// Notify the client that the held capacity completion has been released.
  CapacityCompletionReleased[[= IntegrationCommandDirection{true}]],
  /// Request a hold on the visible read for the supplied compiled index.
  VisibleReadArmRequested[[= IntegrationCommandDirection{false, false, true}]],
  /// Confirm that the server is ready to intercept a visible read.
  VisibleReadArmed[[= IntegrationCommandDirection{true}]],
  /// Identify the visible read held by the server for a particular generation and index.
  VisibleReadHeld[[= IntegrationCommandDirection{true, true, true}]],
  /// Ask the server to release the identified visible read.
  VisibleReadReleaseRequested[[= IntegrationCommandDirection{false, true, true}]],
  /// Report a gallery completion held for the supplied generation and index.
  GalleryReadCompletionHeld[[= IntegrationCommandDirection{true, true, true}]],
  /// Ask the host to change the specified test artifact.
  ArtifactMutationRequested[[= IntegrationCommandDirection{false, false, true}]],
  /// Confirm that the requested artifact change is available.
  ArtifactMutationReady[[= IntegrationCommandDirection{true, false, true}]],
  /// Ask the client for context explaining a failing scenario.
  FailureContextRequested[[= IntegrationCommandDirection{true}]],
};

/// Read the command's sole direction annotation at compile time. Missing or repeated annotations
/// fail compilation.
template <auto Kind>
  requires std::is_enum_v<decltype(Kind)>
[[nodiscard]] consteval IntegrationCommandDirection integration_command_direction() {
  /// Enumeration whose entries carry the reflected direction policy.
  using KindType = decltype(Kind);
  IntegrationCommandDirection result{};
  std::size_t count = 0U;
  template for (constexpr auto enumerator :
                std::define_static_array(std::meta::enumerators_of(^^KindType))) {
    if constexpr (std::meta::extract<KindType>(enumerator) == Kind) {
      template for (constexpr auto annotation :
                    std::define_static_array(std::meta::annotations_of(enumerator))) {
        if constexpr (std::same_as<std::remove_cvref_t<typename[:std::meta::type_of(annotation):]>,
                                   IntegrationCommandDirection>) {
          result = std::meta::extract<IntegrationCommandDirection>(annotation);
          ++count;
        }
      }
    }
  }
  if (count != 1U)
    throw "each integration kind requires its canonical direction";
  return result;
}

/// Visit every command with its value, direction policy and reflected name.
template <class Kind = IntegrationControlKind, class Visitor>
  requires std::is_enum_v<Kind>
constexpr void visit_integration_commands(Visitor&& visitor) {
  template for (constexpr auto entry : mmltk::frameworks::reflection::kReflectedEnumEntries<Kind>) {
    visitor.template operator()<entry.value, integration_command_direction<entry.value>()>(
        entry.name);
  }
}

/// One sequenced acceptance command with additional fields constrained by kind and sender.
struct IntegrationControlReceipt final {
  /// Selects the allowed sender and payload fields.
  IntegrationControlKind kind = IntegrationControlKind::Progress;
  /// Positive message sequence used to distinguish successive receipts.
  MMLTK_MINIMUM_VALUE(std::uint64_t{1U}) std::uint64_t sequence = 0U;
  /// Client progress base and deadline class. Server messages carry zero.
  std::uint64_t progress = 0U;
  /// Integration driver call-site line, positive for failure and zero otherwise.
  std::uint32_t failureline = 0U;
  /// Generation of a held read, required only for commands that identify it.
  std::uint64_t read_generation = 0U;
  /// Compiled item or scenario artifact ordinal where the command permits one.
  std::uint32_t compiled_index = 0U;
  /// Failure context limited to 4096 bytes and empty on other commands.
  MMLTK_MAX_BYTES(4096U) std::string failure {};
  /// Compare the entire message, including sequence and optional context.
  bool operator==(const IntegrationControlReceipt&) const = default;
};
MMLTK_REFLECT_FIELDS(IntegrationCommandDirection)
MMLTK_REFLECT_ENUM(IntegrationControlKind)
MMLTK_REFLECT_FIELDS(IntegrationControlReceipt)
/// Byte limit derived from the original failure field for consistent validation.
inline constexpr std::size_t kIntegrationFailureMaxBytes =
    frameworks::reflection::policy_of_member<&IntegrationControlReceipt::failure>().maximum_bytes;
/// Endpoint whose authority to send a receipt is being checked.
enum class IntegrationSender : std::uint8_t {
  /// Scripted browser driving the acceptance scenario.
  Client,
  /// Native host coordinating scenario gates.
  Server
};
MMLTK_REFLECT_ENUM(IntegrationSender)
/// Deadline class encoded in the low two bits of a monotonically advancing progress value.
enum class IntegrationProgressClass : std::uint8_t {
  /// Apply the allowance for initial application startup.
  startup = 1,
  /// Use the deadline for an ongoing workload.
  work = 2,
  /// Use the deadline for a user interaction.
  interaction = 3
};
MMLTK_REFLECT_ENUM(IntegrationProgressClass)
/// Increment of the progress base that preserves both deadline bits.
inline constexpr std::uint64_t kIntegrationProgressStep = 1ULL << 2;
static_assert([] {
  bool assigned[kIntegrationProgressStep]{};
  for (const auto entry : frameworks::reflection::enum_entries<IntegrationProgressClass>()) {
    const auto code = static_cast<std::uint64_t>(entry.value);
    if (!code || code >= kIntegrationProgressStep || assigned[code])
      return false;
    assigned[code] = true;
  }
  return frameworks::reflection::enum_entries<IntegrationProgressClass>().size() ==
         kIntegrationProgressStep - 1;
}());

/// Decode the low two bits and return no class for an unassigned code.
[[nodiscard]] constexpr std::optional<IntegrationProgressClass> integration_progress_class(
    std::uint64_t progress) noexcept {
  const auto value =
      static_cast<IntegrationProgressClass>(progress & (kIntegrationProgressStep - 1));
  if (!frameworks::reflection::enum_contains(value))
    return {};
  return value;
}
/// Result of checking the receipt kind, sender and allowed payload.
enum class IntegrationReceiptStatus : std::uint8_t {
  /// Unknown command or payload outside its permitted bounds.
  Invalid,
  /// The command is recognized but belongs to the opposite sender.
  WrongDirection,
  /// The sender and every payload field satisfy the command's policy.
  Valid
};

/// Derive validation rules from the original direction annotations without adding wire fingerprint
/// inputs.
namespace integration_receipt {
/// Canonical message type used when reflecting validation fields.
using Receipt = IntegrationControlReceipt;
/// Member whose value selects the direction and payload checks.
inline constexpr auto discriminant = &Receipt::kind;

/// Inclusive range for a numeric field or text byte count.
struct Bounds final {
  /// Largest representable unsigned receipt value.
  static constexpr auto unlimited = std::numeric_limits<std::uint64_t>::max();
  /// Smallest accepted value, defaulting to zero.
  std::uint64_t minimum = 0U;
  /// Largest accepted value, unrestricted by default.
  std::uint64_t maximum = unlimited;

  /// Include both endpoints when checking a field.
  [[nodiscard]] constexpr bool contains(const std::uint64_t value) const noexcept {
    return minimum <= value && value <= maximum;
  }
};

/// Compute the permitted range for a reflected field. Unused fields must be zero or empty.
template <class Field>
[[nodiscard]] consteval Bounds bounds(const IntegrationControlKind kind,
                                      const IntegrationCommandDirection command) {
  /// Declared member type checked against the selected validation rule.
  using Type = typename Field::member_type;
  constexpr auto member = std::meta::reflect_constant(Field::pointer);
  constexpr Bounds unrestricted{}, zero{.maximum = 0U}, nonzero{.minimum = 1U};
  if constexpr (member == std::meta::reflect_constant(&Receipt::failure)) {
    static_assert(std::same_as<Type, std::string> && kIntegrationFailureMaxBytes > 0U);
    return kind == IntegrationControlKind::Failed ? Bounds{.maximum = kIntegrationFailureMaxBytes}
                                                  : zero;
  } else {
    static_assert(std::same_as<Type, std::uint32_t> || std::same_as<Type, std::uint64_t>);
    if constexpr (member == std::meta::reflect_constant(&Receipt::sequence)) {
      constexpr auto policy = frameworks::reflection::policy_of_member<Field::pointer>();
      static_assert(policy.has_minimum && policy.minimum > 0);
      return {.minimum = static_cast<std::uint64_t>(policy.minimum)};
    } else if constexpr (member == std::meta::reflect_constant(&Receipt::progress))
      return command.server ? zero : unrestricted;
    else if constexpr (member == std::meta::reflect_constant(&Receipt::failureline))
      return kind == IntegrationControlKind::Failed ? nonzero : zero;
    else if constexpr (member == std::meta::reflect_constant(&Receipt::read_generation))
      return command.read_generation ? nonzero : zero;
    else if constexpr (member == std::meta::reflect_constant(&Receipt::compiled_index))
      return command.compiled_index ? unrestricted : zero;
    else
      static_assert(false, "unhandled integration receipt member");
  }
}

/// Visit each command with its required sender and a visitor for all nondiscriminant field bounds.
template <class Visitor>
constexpr void visit_checks(Visitor&& visitor) {
  visit_integration_commands([&]<auto Kind, auto Command>(const auto name) {
    constexpr auto sender = Command.server ? IntegrationSender::Server : IntegrationSender::Client;
    visitor.template operator()<Kind, sender>(name, [](auto&& check) {
      frameworks::reflection::visit_record_fields<Receipt>([&]<class Field>(const auto& fact) {
        if constexpr (std::meta::reflect_constant(Field::pointer) !=
                      std::meta::reflect_constant(discriminant))
          check.template operator()<Field, bounds<Field>(Kind, Command)>(fact.member_name);
      });
    });
  });
}
}  // namespace integration_receipt

/// Classify the sender first for a known command, then check field values and text byte counts.
[[nodiscard]] constexpr IntegrationReceiptStatus classify_integration_receipt(
    const IntegrationControlReceipt& receipt, const IntegrationSender sender) noexcept {
  /// Disposition accumulated while visiting matching command rules.
  using Status = IntegrationReceiptStatus;
  auto status = Status::Invalid;
  integration_receipt::visit_checks([&]<auto Kind, auto Sender>(auto, auto visit_fields) {
    if (receipt.*integration_receipt::discriminant != Kind)
      return;
    if (sender != Sender) {
      status = Status::WrongDirection;
      return;
    }
    bool valid = true;
    visit_fields([&]<class Field, auto Bounds>(auto) {
      const auto& value = receipt.*Field::pointer;
      if constexpr (std::same_as<typename Field::member_type, std::string>)
        valid = valid && Bounds.contains(value.size());
      else
        valid = valid && Bounds.contains(value);
    });
    if (valid)
      status = Status::Valid;
  });
  return status;
}
}  // namespace mmltk::controller::contracts
