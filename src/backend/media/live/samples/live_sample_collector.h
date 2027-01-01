#pragma once
#include "backend/media/live/live_collection_state.h"
#include "backend/imaging/visual_geometry.h"
#include "backend/media/live/live_sample_settings.h"
#include "backend/imaging/resample/image_resize.h"
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <stdexcept>

namespace mmltk::backend::ml::runtime {
struct AnalysisCatalog;
}

namespace mmltk::backend::media::live {
class LiveDetectionCompletion;
struct LiveFrameDecisions;

/// Freeze resolved sample geometry and directory choices for a collection destination.
struct LiveSampleDestination final {
  /// Name the base output directory before adding any crop profile component.
  std::string directory{};
  /// Identify the reference dataset used for save settings, cleared for profile-based native crops.
  std::string bin{};
  /// Choose actual capture size or use the resolved target extent.
  LiveSaveSize size{};
  /// Give target pixel dimensions when capture sizing is disabled.
  imaging::VisualExtent extent{};
  /// Map the captured region to the target canvas using the resolved resampling mode.
  imaging::resample::ImageResizeMode resize{};
  /// Select a zero-based learning crop below the region limit together with a profile lookup.
  std::optional<std::uint16_t> learning_crop{};
  /// Resolve native crop dimensions to immutable output vocabulary when a learning crop is
  /// selected.
  LiveCropProfileLookup profile_for_crop{};
  /// Check every destination choice including selection and lookup function identity.
  bool operator==(const LiveSampleDestination&) const = default;
};

/// Signal a temporary manual Keep refusal during preparation, draining or writer saturation.
class LiveSampleBusy final : public std::runtime_error {
public:
  /// Preserve the specific admission obstacle as the exception message.
  using std::runtime_error::runtime_error;
};

/// Share bounded sample writers between nonblocking manual Keep and analyzer reservations that may
/// wait.
class LiveSampleCollector final {
  class Impl;

public:
  /// Own one analyzer admission reservation without prolonging collector lifetime.
  class Credit final {
  public:
    /// Create an empty reservation with no credit to return.
    Credit() = default;
    /// Transfer an issued credit without increasing the reservation count.
    Credit(Credit&&) noexcept = default;
    /// Return any existing credit before taking over the incoming reservation.
    Credit& operator=(Credit&&) noexcept;
    /// Return an unconsumed reservation to a surviving collector.
    ~Credit();

    /// Recognize an issued ownership identity even after the collector has expired.
    [[nodiscard]] explicit operator bool() const noexcept {
      // An issued reservation retains its ownership identity even after the collector expires.
      const std::weak_ptr<Impl> empty;
      return owner_.owner_before(empty) || empty.owner_before(owner_);
    }

    /// Consume exactly once with a nonnull completion, returning capacity before evaluating active
    /// automatic collection and rejecting reuse.
    void Complete(const std::shared_ptr<const LiveDetectionCompletion>&) &&;

  private:
    /// Remember the issuing collector weakly after incrementing its reserved count.
    explicit Credit(const std::shared_ptr<Impl>& owner) noexcept : owner_(owner) {}

    /// Disarm this credit and restore capacity if the issuer still exists.
    void Release() noexcept;
    /// Preserve the reservation's ownership identity without holding the collector open.
    std::weak_ptr<Impl> owner_;
    friend class LiveSampleCollector;
  };

  /// Receive owned status snapshots on the notification thread outside the admission lock.
  using Changed = std::function<void(LiveCollectionState)>;
  /// Create a bounded collector with optional change delivery and deferred writer startup.
  explicit LiveSampleCollector(Changed = {});
  /// Drain accepted work and stop background delivery before releasing the collector.
  ~LiveSampleCollector();
  /// Prevent copying the owner responsible for outstanding reservations.
  LiveSampleCollector(const LiveSampleCollector&) = delete;
  /// Prevent assignment from replacing active writer queues.
  LiveSampleCollector& operator=(const LiveSampleCollector&) = delete;
  /// Require matched crop and profile selection, force native sizing for learning crops and fail
  /// active collection on destination loss.
  void Configure(std::optional<LiveSampleDestination>, std::string error = {},
                 std::function<void()> revalidate = {});
  /// Enter preparation when open, inactive, drained and outside an existing preparation phase,
  /// throwing otherwise.
  void PrepareStart();
  /// Block new manual writes and pause active analyzer reservations while a new destination is
  /// resolved.
  void ResolveDestination();
  /// Disable automatic admission and expose the supplied collection failure.
  void Reject(std::string_view reason);
  /// Reject absent or nonforeground catalogs and validate the label schema for directory output.
  static void RequireCatalog(const ml::runtime::AnalysisCatalog&);
  /// Start a fresh run with a valid catalog and configured destination only when open, inactive and
  /// drained.
  void Start(const ml::runtime::AnalysisCatalog&);
  /// End automatic collection without blocking while admitted jobs finish.
  void Stop() noexcept;
  /// Close reservations permanently, drain pending writes and workers, then stop and join the
  /// notifier.
  void Shutdown() noexcept;
  /// Read whether automatic collection is enabled under the collector lock.
  [[nodiscard]] bool active() const;
  /// Wait for bounded analysis credit even across activation, returning empty on cancellation or
  /// permanent shutdown.
  [[nodiscard]] Credit Reserve(std::stop_token);
  /// Reuse or queue an explicit complete selection without waiting for capacity, throwing on
  /// temporary pressure or invalid input.
  [[nodiscard]] LiveSampleIdentity Keep(std::shared_ptr<const LiveDetectionCompletion>,
                                        std::shared_ptr<const LiveFrameDecisions>);
  /// Look up a receipt by completion ownership and configured crop profile or return empty.
  [[nodiscard]] std::optional<LiveSampleIdentity> Find(
      const std::shared_ptr<const LiveDetectionCompletion>&) const;
  /// Materialize current progress and outstanding sample receipts under the collector lock.
  [[nodiscard]] LiveCollectionState state() const;

private:
  /// Own the shared admission and writer state addressed weakly by analyzer credits.
  std::shared_ptr<Impl> impl_;
};
}  // namespace mmltk::backend::media::live
