#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <stdexcept>
#include <string>
#include <utility>
#include "frameworks/reflection/reflection_metadata.h"

namespace mmltk::controller {
/// Deliver a system event by value so a receiver can retain or queue the payload.
template <class Event>
using SystemEventSink = std::function<void(Event)>;

/// Associate a settings-bearing snapshot member with the source of its native defaults.
template <auto SnapshotMember, auto DefaultsFactory>
struct SettingsSurface final {
  /// Select the settings value from an instance of the system snapshot.
  static constexpr auto snapshot_member = SnapshotMember;
  /// Produce defaults for the same settings type when deriving the client projection.
  static constexpr auto defaults_factory = DefaultsFactory;
};

/// Describe which parts of an ordinary system cross the application boundary.
namespace contracts::reflection {
/// Mark the method or field that supplies a browser capability.
namespace direct {
/// Identify a request that the browser tracks until a correlated reply arrives.
struct IntentEndpoint final {
  /// All intent markers carry the same request semantics.
  constexpr bool operator==(const IntentEndpoint&) const noexcept = default;
};

/// Identify compact one-way input and its local queue policy.
struct InteractionEndpoint final {
  /// Allow an unsent tail input for the same endpoint to yield to a newer one.
  bool replaceable = false;
  /// Compare the replacement policy independently of the method identity.
  constexpr bool operator==(const InteractionEndpoint&) const noexcept = default;
};

/// Designate the request field naming the native target of a file picker.
struct FileDialogFieldIdentity final {
  /// Any two file-target markers represent the same field role.
  constexpr bool operator==(const FileDialogFieldIdentity&) const noexcept = default;
};

/// Identify the collection of edits in a typed settings transaction.
struct SettingsUpdateValues final {
  /// Compare the settings-edit role independently of the actual values.
  constexpr bool operator==(const SettingsUpdateValues&) const noexcept = default;
};
}  // namespace direct

/// Describe the state a new peer needs from an ordinary system.
struct Snapshot final {
  /// Positive byte ceiling checked against output capacity during schema generation.
  std::size_t byte_budget = 0U;
  /// Compare the declared snapshot budgets.
  constexpr bool operator==(const Snapshot&) const noexcept = default;
};
/// Specify what the receiver may miss while a browser queue is congested.
enum class EventDelivery : std::uint8_t {
  /// Permit loss of individual updates such as intermediate progress.
  Transient,
  /// Preserve the transition or end the peer session if continuity is lost.
  Critical,
  /// Coalesce pending state for the same system and event using the snapshot revision.
  LatestState,
};
MMLTK_REFLECT_ENUM(EventDelivery)

/// Expose a system event alternative to browser peers.
struct Event final {
  /// Queue policy used when publishing this alternative.
  EventDelivery delivery = EventDelivery::Transient;
  /// Compare how two published alternatives are delivered.
  constexpr bool operator==(const Event&) const noexcept = default;
};
}  // namespace contracts::reflection

/// Expose a public instance method with at most one by-value request and a value or void result.
#define MMLTK_INTENT [[= ::mmltk::controller::contracts::reflection::direct::IntentEndpoint{}]]
/// Expose a void method accepting one compact request. Pass true for replaceable input.
#define MMLTK_INTERACTION(...) \
  [[= ::mmltk::controller::contracts::reflection::direct::InteractionEndpoint{__VA_ARGS__}]]
/// Select the single system snapshot method and declare its encoded byte allowance.
#define MMLTK_SNAPSHOT(...) [[= ::mmltk::controller::contracts::reflection::Snapshot{__VA_ARGS__}]]
/// Publish an event alternative with the chosen delivery policy. Unmarked alternatives stay local.
#define MMLTK_EVENT(kind)                                \
  [[= ::mmltk::controller::contracts::reflection::Event{ \
    ::mmltk::controller::contracts::reflection::EventDelivery::kind}]]

/// Share application values and admission failures across systems and browser code.
namespace contracts {
/// Classify an operation failure independently of its human-readable detail.
enum class ApplicationErrorCategory : std::uint8_t {
  /// The request fails validation or names an invalid target.
  InvalidIntent,
  /// An operation already occupies the requested resource.
  Busy,
  /// A required system, device or capability is unavailable.
  Unavailable,
  /// The operation could not complete for another reason.
  Failed,
};
MMLTK_REFLECT_ENUM(ApplicationErrorCategory)

/// Carry a domain failure through native dispatch to a typed application error.
class ApplicationError : public std::runtime_error {
public:
  /// Preserve the category with a copy of the diagnostic text.
  ApplicationError(ApplicationErrorCategory category, std::string detail)
      : std::runtime_error(std::move(detail)), category_(category) {}

  /// Return the category for the reply without parsing the diagnostic.
  [[nodiscard]] ApplicationErrorCategory category() const noexcept { return category_; }

private:
  /// Stable classification retained when the diagnostic is normalized for transport.
  ApplicationErrorCategory category_;
};

/// Reject invalid application input before the requested operation can proceed.
class InvalidIntentError final : public ApplicationError {
public:
  /// Attach the validation reason to an invalid-request reply.
  explicit InvalidIntentError(std::string detail)
      : ApplicationError(ApplicationErrorCategory::InvalidIntent, std::move(detail)) {}
};

/// Report that current work prevents admission of another operation.
class BusyError final : public ApplicationError {
public:
  /// Describe the conflicting work to the caller.
  explicit BusyError(std::string detail)
      : ApplicationError(ApplicationErrorCategory::Busy, std::move(detail)) {}
};

/// Report a missing prerequisite for the requested operation.
class UnavailableError final : public ApplicationError {
public:
  /// Identify the unavailable resource or capability.
  explicit UnavailableError(std::string detail)
      : ApplicationError(ApplicationErrorCategory::Unavailable, std::move(detail)) {}
};

/// Report an application failure without a more specific admission category.
class FailedError final : public ApplicationError {
public:
  /// Retain the underlying failure detail for dispatch.
  explicit FailedError(std::string detail)
      : ApplicationError(ApplicationErrorCategory::Failed, std::move(detail)) {}
};
}  // namespace contracts
}  // namespace mmltk::controller
