#pragma once
#include "frameworks/reflection/reflected_declarations.h"
#include "frameworks/reflection/reflection_metadata.h"
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include "mmltk/frameworks/reflection/materializer.h"
#include "provider_family.h"
#include "workflow/workflows.h"

namespace mmltk::controller::contracts {
/// Maximum number of remote training offers in a query or snapshot.
inline constexpr std::size_t kProviderOfferCapacity = 32U;
/// Byte limit applied separately to provider image and template text.
inline constexpr std::size_t kProviderTextCapacity = 1024U;
/// Byte limit for retained provider diagnostics.
inline constexpr std::size_t kProviderDetailCapacity = 4096U;

/// Copy the provider message up to its diagnostic byte budget.
[[nodiscard]] inline std::string bounded_provider_detail(const std::string_view value) {
  const std::size_t size =
      value.size() < kProviderDetailCapacity ? value.size() : kProviderDetailCapacity;
  return {value.data(), size};
}

/// Offer shared by training workers and browser snapshots. Provider configuration and runtime
/// objects stay in the service.
struct ProviderOffer final {
  /// Positive marketplace identifier used when selecting the offer.
  int offer_id = 0;
  /// Provider's GPU model label, limited to 128 bytes.
  MMLTK_MAX_BYTES(128U) std::string gpu_name {};
  /// Positive number of accelerators included in the offer.
  int gpu_count = 0;
  /// Reported GPU memory in GiB, finite and nonnegative.
  double gpu_ram_gib = 0.0;
  /// Finite nonnegative rental cost in dollars per hour.
  double hourly_price = 0.0;
  /// Provider reliability score from zero through one.
  double reliability = 0.0;
  /// Provider location label, limited to 128 bytes.
  MMLTK_MAX_BYTES(128U) std::string location {};
  /// Supported accelerator category used for search filtering.
  ProviderGpuFamily family = ProviderGpuFamily::A100;

  /// Check identity, accelerator count, text bounds, finite metrics and recognized family.
  [[nodiscard]] bool valid() const noexcept {
    return offer_id > 0 && gpu_count > 0 && gpu_name.size() <= 128U && location.size() <= 128U &&
           std::isfinite(gpu_ram_gib) && gpu_ram_gib >= 0.0 && std::isfinite(hourly_price) &&
           hourly_price >= 0.0 && std::isfinite(reliability) && reliability >= 0.0 &&
           reliability <= 1.0 && valid_provider_family(family);
  }

  /// Compare the offer identity and all displayed marketplace facts.
  bool operator==(const ProviderOffer&) const = default;
};

/// Search constraints and launch defaults for remote training.
struct ProviderPreferences final {
  /// Smallest acceptable accelerator count, greater than zero.
  int minimum_gpus = 4;
  /// Number of results requested, from one through the offer capacity.
  std::uint32_t result_limit = 2U;
  /// Nonempty list of permitted accelerator families without duplicates.
  MMLTK_MAX_ITEMS(kProviderFamilyCapacity) std::vector<ProviderGpuFamily> families {};
  /// Required container image for a new instance.
  MMLTK_MAX_BYTES(kProviderTextCapacity) std::string image {};
  /// Optional provider template text for instance creation.
  MMLTK_MAX_BYTES(kProviderTextCapacity) std::string template_text {};

  /// Check positive limits, recognized distinct families and bounded launch text.
  [[nodiscard]] bool valid() const noexcept {
    if (minimum_gpus <= 0 || result_limit == 0U || result_limit > kProviderOfferCapacity ||
        families.empty() || image.empty() || image.size() > kProviderTextCapacity ||
        template_text.size() > kProviderTextCapacity) {
      return false;
    }
    std::array<bool, kProviderFamilyCapacity> seen{};
    for (const auto family : families) {
      if (!valid_provider_family(family))
        return false;
      auto& present = seen[static_cast<std::size_t>(family)];
      if (present)
        return false;
      present = true;
    }
    return true;
  }
};

/// Request a fresh search using the current training provider preferences.
struct[[= mmltk::controller::contracts::reflection::feature_scope(
    mmltk::controller::contracts::FeatureId::Train)]] ProviderQueryIntent final {};

/// Select a remote offer by its provider-issued identity.
struct[[= mmltk::controller::contracts::reflection::feature_scope(
    mmltk::controller::contracts::FeatureId::Train)]] ProviderOfferIdentity final {
  /// Positive identifier of the desired marketplace offer.
  int offer_id = 0;

  /// Reject zero and negative offer identifiers.
  [[nodiscard]] bool valid() const noexcept { return offer_id > 0; }

  /// Compare provider-assigned offer numbers.
  bool operator==(const ProviderOfferIdentity&) const = default;
};

/// Clear cached offers and selection, requesting cancellation if a query is underway.
struct[[= mmltk::controller::contracts::reflection::feature_scope(
    mmltk::controller::contracts::FeatureId::Train)]] ProviderClearIntent final {};

/// Start an existing remote instance or create one from the selected offer.
struct[[= mmltk::controller::contracts::reflection::feature_scope(
    mmltk::controller::contracts::FeatureId::Train)]] ProviderStartIntent final {};

/// Ask the provider to stop the current training instance.
struct[[= mmltk::controller::contracts::reflection::feature_scope(
    mmltk::controller::contracts::FeatureId::Train)]] ProviderStopIntent final {};
/// Disposition of a provider offer search.
enum class ProviderQueryOutcome : std::uint8_t {
  /// No search result has been recorded.
  Idle,
  /// Search completed with zero or more offers.
  Succeeded,
  /// Search ended with a provider error.
  Failed,
  /// Search stopped in response to cancellation.
  Cancelled,
  /// The search request was declined.
  Rejected
};
/// Last known state of the remote training instance.
enum class RemoteSessionPhase : std::uint8_t {
  /// No instance is currently associated with the session.
  Absent,
  /// The provider reports an active instance.
  Running,
  /// The instance exists and has been stopped.
  Stopped,
  /// The remote state could not be determined.
  Unknown
};
/// Result of requesting a change to the training instance.
enum class RemoteOperationOutcome : std::uint8_t {
  /// No remote mutation has been reported.
  Idle,
  /// The requested change was confirmed.
  Applied,
  /// The requested change failed.
  Failed,
  /// The effect remains uncertain and may require reconciliation.
  Inconclusive,
  /// The operation ended in cancellation.
  Cancelled,
  /// A stop request is pending while the operation settles.
  CancellationRequested,
  /// The remote change was declined.
  Refused
};
/// Action requested from the remote instance provider.
enum class ProviderMutation : std::uint8_t {
  /// Provision an instance using the selected offer.
  Create,
  /// Resume an existing remote instance.
  Start,
  /// Suspend the remote instance without requesting deletion.
  Stop
};

/// Return the expected remote state after a mutation, running for creation or start and stopped for
/// stop.
[[nodiscard]] constexpr RemoteSessionPhase requested_provider_phase(
    ProviderMutation mutation) noexcept {
  return mutation == ProviderMutation::Stop ? RemoteSessionPhase::Stopped
                                            : RemoteSessionPhase::Running;
}
/// Confidence in the actual effect of an instance mutation.
enum class ProviderReconciliationDisposition : std::uint8_t {
  /// Evidence confirms the requested effect.
  Applied,
  /// Evidence confirms the requested effect did not occur.
  NotApplied,
  /// Available evidence cannot establish whether the change took effect.
  Inconclusive
};

/// Complete query worker reply. Provider errors travel as outcomes independently of process
/// failures.
struct ProviderQueryResult final {
  /// Final search disposition, defaulting to failure.
  ProviderQueryOutcome outcome = ProviderQueryOutcome::Failed;
  /// Bounded list of distinct offers returned only on success.
  MMLTK_MAX_ITEMS(kProviderOfferCapacity) std::vector<ProviderOffer> offers {};
  /// Optional explanation of an unsuccessful search.
  MMLTK_MAX_BYTES(kProviderDetailCapacity) std::string detail {};

  /// Reject idle replies, invalid or duplicate offers, excess data and payloads inconsistent with
  /// the outcome.
  [[nodiscard]] bool valid() const noexcept {
    if (offers.size() > kProviderOfferCapacity || detail.size() > kProviderDetailCapacity)
      return false;
    switch (outcome) {
      case ProviderQueryOutcome::Succeeded:
        if (!detail.empty())
          return false;
        break;
      case ProviderQueryOutcome::Failed:
      case ProviderQueryOutcome::Cancelled:
      case ProviderQueryOutcome::Rejected:
        return offers.empty();
      case ProviderQueryOutcome::Idle:
        return false;
      default:
        return false;
    }
    for (auto current = offers.begin(); current != offers.end(); ++current) {
      if (!current->valid())
        return false;
      for (auto prior = offers.begin(); prior != current; ++prior)
        if (prior->offer_id == current->offer_id)
          return false;
    }
    return true;
  }
};

/// Return a checked response or replace malformed provider data with a bounded failure.
[[nodiscard]] inline ProviderQueryResult normalize_provider_query_result(
    ProviderQueryResult result) {
  if (!result.valid())
    return {.outcome = ProviderQueryOutcome::Failed,
            .detail = bounded_provider_detail("provider returned an invalid result")};
  result.detail = bounded_provider_detail(result.detail);
  return result;
}

/// Worker's assessment of a remote change, including uncertainty after cancellation.
struct ProviderEffectResult final {
  /// Whether the requested effect can be established.
  ProviderReconciliationDisposition disposition = ProviderReconciliationDisposition::Inconclusive;
  /// Observed remote identifier, or zero when none is available.
  int instance_id = 0;
  /// Whether cancellation accompanied an unapplied or uncertain effect.
  bool cancelled = false;
  /// Bounded explanation of an unresolved or unsuccessful change.
  MMLTK_MAX_BYTES(kProviderDetailCapacity) std::string detail {};

  /// Require a nonnegative identifier and bounded detail consistent with disposition and
  /// cancellation.
  [[nodiscard]] bool valid() const noexcept {
    if (instance_id < 0 || detail.size() > kProviderDetailCapacity)
      return false;
    switch (disposition) {
      case ProviderReconciliationDisposition::Applied:
        return !cancelled && detail.empty();
      case ProviderReconciliationDisposition::NotApplied:
        return instance_id == 0;
      case ProviderReconciliationDisposition::Inconclusive:
        return true;
    }
    return false;
  }
};

/// Report a confirmed absence of effect, copying bounded detail and any cancellation flag.
[[nodiscard]] inline ProviderEffectResult provider_effect_not_applied(
    const std::string_view detail, const bool cancelled = false) {
  return {.disposition = ProviderReconciliationDisposition::NotApplied,
          .instance_id = 0,
          .cancelled = cancelled,
          .detail = bounded_provider_detail(detail)};
}

/// Report uncertainty without asserting an instance identity, retaining bounded detail and
/// cancellation.
[[nodiscard]] inline ProviderEffectResult provider_effect_inconclusive(
    const std::string_view detail, const bool cancelled = false) {
  return {.disposition = ProviderReconciliationDisposition::Inconclusive,
          .instance_id = 0,
          .cancelled = cancelled,
          .detail = bounded_provider_detail(detail)};
}

/// Published training offer list, selection and query status.
struct ProviderOfferState final {
  /// Last reported search result.
  ProviderQueryOutcome outcome = ProviderQueryOutcome::Idle;
  /// Version distinguishing changes to offers or selection.
  std::uint64_t revision = 0U;
  /// Whether clearing the list requested an active search to stop.
  bool cancellation_requested = false;
  /// Bounded marketplace results available for selection.
  MMLTK_MAX_ITEMS(kProviderOfferCapacity) std::vector<ProviderOffer> offers {};
  /// Chosen offer identity, absent when the selection is clear.
  std::optional<ProviderOfferIdentity> selected{};
  /// Latest user-visible query or cancellation message.
  MMLTK_MAX_BYTES(kProviderDetailCapacity) std::string detail {};
  /// Compare the offer snapshot, including revision and cancellation state.
  bool operator==(const ProviderOfferState&) const = default;
};

/// Observed remote training instance and outstanding reconciliation state.
struct RemoteSessionState final {
  /// Last known lifecycle state reported for the remote instance.
  RemoteSessionPhase phase = RemoteSessionPhase::Absent;
  /// Disposition of the most recent requested change.
  RemoteOperationOutcome outcome = RemoteOperationOutcome::Idle;
  /// Version of the published remote session observations.
  std::uint64_t revision = 0U;
  /// Provider identifier associated with this session, zero when unavailable.
  int instance_id = 0;
  /// Whether the controller still needs to establish the remote effect.
  bool reconciliation_pending = false;
  /// Bounded explanation of the latest remote result.
  MMLTK_MAX_BYTES(kProviderDetailCapacity) std::string detail {};
  // CLEANUP-IGNORE: Equality closes the canonical provider state declaration before its reflected inventory.
  /// Compare the instance, lifecycle, revision and reconciliation facts.
  bool operator==(const RemoteSessionState&) const = default;
};
// CLEANUP-IGNORE: Provider reflection entries are the canonical compile-time inventory for generated consumers.
MMLTK_REFLECT_FIELDS(ProviderOffer)
// CLEANUP-IGNORE: ProviderPreferences remains a separately named reflected domain type.
MMLTK_REFLECT_FIELDS(ProviderPreferences)
MMLTK_REFLECT_FIELDS(ProviderQueryIntent)
MMLTK_REFLECT_FIELDS(ProviderOfferIdentity)
MMLTK_REFLECT_FIELDS(ProviderClearIntent)
MMLTK_REFLECT_FIELDS(ProviderStartIntent)
MMLTK_REFLECT_FIELDS(ProviderStopIntent)
MMLTK_REFLECT_FIELDS(ProviderQueryResult)
MMLTK_REFLECT_FIELDS(ProviderEffectResult)
MMLTK_REFLECT_FIELDS(ProviderOfferState)
MMLTK_REFLECT_FIELDS(RemoteSessionState)
MMLTK_REFLECT_ENUM(ProviderQueryOutcome)
MMLTK_REFLECT_ENUM(RemoteSessionPhase)
MMLTK_REFLECT_ENUM(RemoteOperationOutcome)
MMLTK_REFLECT_ENUM(ProviderMutation)
MMLTK_REFLECT_ENUM(ProviderReconciliationDisposition)
}  // namespace mmltk::controller::contracts
