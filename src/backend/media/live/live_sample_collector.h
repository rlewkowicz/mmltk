#pragma once
#include "live_collection_state.h"
#include "src/backend/imaging/visual_geometry.h"
#include "live_sample_settings.h"
#include "src/backend/imaging/resample/image_resize.h"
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
struct LiveSampleDestination final {
 std::string directory{}, bin{};
 LiveSaveSize size{};
 imaging::VisualExtent extent{};
 imaging::resample::ImageResizeMode resize{};
 bool operator==(const LiveSampleDestination&) const = default;
};
class LiveSampleBusy final : public std::runtime_error {
public:
 using std::runtime_error::runtime_error;
};
// Forward reservations and manual Keep share bounded writer capacity.
// Only the analyzer waits for an automatic reservation.
class LiveSampleCollector final {
 class Impl;

public:
 class Credit final {
 public:
  Credit() = default;
  Credit(Credit&&) noexcept = default;
  Credit& operator=(Credit&&) noexcept;
  ~Credit();
  [[nodiscard]] explicit operator bool() const noexcept {
   // An issued reservation retains its ownership identity even after the collector expires.
   const std::weak_ptr<Impl> empty;
   return owner_.owner_before(empty) || empty.owner_before(owner_);
  }
  void Complete(const std::shared_ptr<const LiveDetectionCompletion>&) &&;

 private:
  explicit Credit(const std::shared_ptr<Impl>& owner) noexcept : owner_(owner) {}
  void Release() noexcept;
  std::weak_ptr<Impl> owner_;
  friend class LiveSampleCollector;
 };
 using Changed = std::function<void(LiveCollectionState)>;
 explicit LiveSampleCollector(Changed = {});
 ~LiveSampleCollector();
 LiveSampleCollector(const LiveSampleCollector&) = delete;
 LiveSampleCollector& operator=(const LiveSampleCollector&) = delete;
 void Configure(std::optional<LiveSampleDestination>, std::string error = {}, std::function<void()> revalidate = {});
 void PrepareStart();
 void ResolveDestination();
 void Reject(std::string_view reason);
 static void RequireCatalog(const ml::runtime::AnalysisCatalog&);
 void Start(const ml::runtime::AnalysisCatalog&);
 void Stop() noexcept;
 void Shutdown() noexcept;
 [[nodiscard]] bool active() const;
 // Cancellation or permanent collector shutdown returns an empty reservation.
 [[nodiscard]] Credit Reserve(std::stop_token);
 [[nodiscard]] LiveSampleIdentity Keep(std::shared_ptr<const LiveDetectionCompletion>, std::shared_ptr<const LiveFrameDecisions>);
 [[nodiscard]] std::optional<LiveSampleIdentity> Find(const std::shared_ptr<const LiveDetectionCompletion>&) const;
 [[nodiscard]] LiveCollectionState state() const;

private:
 std::shared_ptr<Impl> impl_;
};
}  // namespace mmltk::backend::media::live
