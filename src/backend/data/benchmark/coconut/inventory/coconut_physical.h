#pragma once  // backend.data private implementation boundary
#include "storage/storage_reservation.h"
#include "coconut/detail/coconut_catalog.h"
#include "coconut_inventory.h"
#include "acquisition/detail/benchmark_download.h"
#include "compile_resources.h"
#include "images/benchmark_image_facts.h"
#include "pipeline/detail/benchmark_trace.h"
#include "common/types/cancellation_observation.h"
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <map>
#include <filesystem>
#include <functional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace mmltk::backend::data::benchmark_internal {
/// Pairs a recipe's image archive declaration with its current acquisition result.
struct AdmittedRecipeArchive {
  /// Records the stable physical namespace, shard and expected artifact metadata.
  RecipeImageArchive origin;
  /// Identifies the active downloaded or admitted cached archive generation.
  DownloadResult download;
};
struct BenchmarkCacheLayout;
class BenchmarkCompilePipeline;
struct CoconutPhysicalImage;
struct CoconutInventoryImage;
struct CoconutRecord;
struct CachedImageDirectory;
class NormalizedAnnotationReadView;
/// Borrows the supported physical namespaces for an edition and rejects unknown editions.
[[nodiscard]] std::span<const CoconutImageNamespace> coconut_release_sources(CoconutEdition);

/// Reports a missing or ambiguous physical image together with the affected release and ID.
class CoconutPhysicalMembershipError final : public std::runtime_error {
public:
  /// Captures the release, image ID and contextual lookup diagnostic.
  CoconutPhysicalMembershipError(CoconutEdition edition, std::uint64_t image_id,
                                 std::string message)
      : std::runtime_error(std::move(message)), edition_(edition), image_id_(image_id) {}

  /// Returns the release edition that requested the failed join.
  [[nodiscard]] CoconutEdition edition() const noexcept { return edition_; }

  /// Returns the unresolved physical identifier.
  [[nodiscard]] std::uint64_t image_id() const noexcept { return image_id_; }

private:
  /// Retains the requesting edition for error handling.
  CoconutEdition edition_;
  /// Retains the image identifier for contextual rejection.
  std::uint64_t image_id_;
};

/// Summarizes full inventory dependencies shared by all selections, including unselected images.
class CoconutPhysicalDependencies final {
public:
  /// Records the image's shard generation and rejects different archive identities for the same
  /// shard.
  void add(const CoconutPhysicalImage&);

private:
  friend class CoconutPhysicalMembership;
  /// Maps each contributing shard to its recorded archive identity.
  std::map<std::uint16_t, std::string> shards_;
};

/// Joins compile-local physical inputs while callers keep acquisition slots stable and replace
/// sources only after withdrawal and settlement.
class CoconutPhysicalMembership final {
  struct Impl;

public:
  /// Observes individual image completion or source progress synchronously with a borrowed archive
  /// and entry count.
  using Progress = std::function<void(CoconutEdition, const AdmittedRecipeArchive&,
                                      std::uint64_t image_id, std::uint64_t entries)>;
  /// Requests repair from the owner of a borrowed archive with a contextual diagnostic.
  using Repair = std::function<void(AdmittedRecipeArchive&, std::string)>;
  /// Binds stable acquisition slots, cache, storage and pipeline owners through importer retirement
  /// and derives edition routes from the catalog.
  CoconutPhysicalMembership(std::span<AdmittedRecipeArchive>, const CoconutRecipeCatalog&,
                            bool explicit_catalog, const BenchmarkCacheLayout&,
                            detail::StorageReservationPool&, BenchmarkCompilePipeline&,
                            mmltk::common::concurrency::CancellationObservation = {}, Progress = {},
                            Repair = {}, BenchmarkTraceSink = {});
  /// Borrows validated standalone image rows for the owner's lifetime and rejects duplicate
  /// namespace and ID pairs.
  explicit CoconutPhysicalMembership(std::span<const CoconutPhysicalImage>,
                                     mmltk::common::concurrency::CancellationObservation = {});
  /// Releases membership state without extending the lifetime of borrowed source data.
  ~CoconutPhysicalMembership();
  /// Keeps one owner for the active physical join registry.
  CoconutPhysicalMembership(const CoconutPhysicalMembership&) = delete;
  /// Prevents replacement of membership state by copy assignment.
  CoconutPhysicalMembership& operator=(const CoconutPhysicalMembership&) = delete;

  /// Shares one observation across copies and withdraws only that callback when its last handle is
  /// released.
  class Registration final {
  public:
    /// Creates an empty registration with no pending observation.
    Registration() = default;

    /// Reports whether this handle owns an observation.
    explicit operator bool() const noexcept { return bool(state_); }

    /// Returns true when no observation is attached or its completion has settled.
    [[nodiscard]] bool ready() const;
    /// Attaches a completion callback when registered, receiving any notification failure.
    void subscribe(std::function<void(std::exception_ptr)>) const;

  private:
    friend class CoconutPhysicalMembership;
    struct State;
    /// Shares callback custody across copies of this registration.
    std::shared_ptr<State> state_;
  };

  /// Pairs one generation's physical facts with an independently retained next-change subscription.
  struct Readiness {
    /// Provides an early header-admitted identity or terminal member including unreadable images,
    /// without guaranteeing usable pixels. Membership remains provisional until selection settles.
    std::optional<CoconutPhysicalImage> image;
    /// Identifies the membership revision observed while installing the subscription.
    std::uint64_t generation = 0;
    /// Reports source or pixel settlement independently of early recovery readiness.
    bool terminal = false;
    /// Observes the next matching physical change from the same locked snapshot.
    Registration changed;
  };

  /// Registers for changes while observing identity, handing off eligible repairs outside the lock
  /// and returning no image for terminal absence or ambiguity. The snapshot and subscription share
  /// a generation lock. Terminal source settlement is independent of recovery readiness.
  [[nodiscard]] Readiness readiness(CoconutEdition, const CoconutRecord&) const;
  /// Validates annotation identity without physical I/O or waiting and may return a provisional
  /// member for normalization only.
  [[nodiscard]] CoconutPhysicalImage identify(CoconutEdition, const CoconutRecord&) const;
  /// Returns the compile-local label join root shared by training and unlabeled COCO or an empty
  /// standalone path.
  [[nodiscard]] std::filesystem::path identity_root(CoconutImageNamespace) const;
  /// Publishes admitted images from one controller's forward source walk and returns false for a
  /// miss during cache-only probing.
  bool consume(
      AdmittedRecipeArchive&,
      const std::function<void(const CoconutPhysicalImage&, std::string_view)>& rejected = {},
      bool cache_only = false);
  /// Returns the archive's current cache path, generation, completed image count, encoded bytes and
  /// reuse status.
  [[nodiscard]] CachedImageDirectory summary(const AdmittedRecipeArchive&) const;
  /// Installs a downloaded generation and charges an attempt, withdrawing stale routes and
  /// invalidating proofs on replacement.
  void admitted(AdmittedRecipeArchive&, DownloadResult, bool replacement = false);
  /// Reports whether the tracked archive has remaining admissions under its three-attempt limit.
  [[nodiscard]] bool can_retry(const AdmittedRecipeArchive&) const;
  /// Waits cancellably for all archives or those routed to one edition to settle.
  void wait_sources(std::optional<CoconutEdition> = {}) const;
  /// Reports whether every tracked archive has settled discovery.
  [[nodiscard]] bool discovery_complete() const;
  /// Marks a source terminal without further repair attempts and wakes its observers.
  void unavailable(AdmittedRecipeArchive&);
  /// Tests whether the exact borrowed archive participates in this edition.
  [[nodiscard]] bool eligible(CoconutEdition, const AdmittedRecipeArchive&) const;
  /// Serializes current or recorded shard generations for an edition and namespace, using all
  /// eligible shards for an empty dependency set.
  [[nodiscard]] std::string dependency_identity(CoconutEdition, CoconutImageNamespace,
                                                const CoconutPhysicalDependencies& = {},
                                                bool current = true) const;
  /// Removes affected joins and retires their pipeline work before the caller mutates an archive,
  /// preserving independent sources.
  void withdraw(const AdmittedRecipeArchive&);
  /// Waits for a physical annotation join and any applicable repairs, reporting missing or
  /// ambiguous identities separately from pixel eligibility.
  [[nodiscard]] CoconutPhysicalImage resolve(CoconutEdition, const CoconutRecord&) const;
  /// Rechecks an existing member against settled inventory using its filename and namespace hint.
  [[nodiscard]] CoconutPhysicalImage resolve(CoconutEdition, const CoconutPhysicalImage&) const;
  /// Returns the current per-image pipeline publication or an empty standalone handle.
  [[nodiscard]] BenchmarkSourcePublication label_publication(CoconutEdition,
                                                             const CoconutPhysicalImage&) const;
  /// Borrows a verified unambiguous row while its source remains stable or returns null.
  [[nodiscard]] const CoconutPhysicalImage* find(CoconutImageNamespace,
                                                 std::uint64_t) const noexcept;

private:
  /// Shares the registry used to route independent observations and source updates.
  std::shared_ptr<Impl> impl_;
};
}  // namespace mmltk::backend::data::benchmark_internal
