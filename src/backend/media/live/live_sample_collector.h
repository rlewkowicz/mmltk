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
// Completion and manual Keep share the segment allocator. Only the single analyzer
// calls WaitForCredit. Capture producers and UI workers never wait on writer storage.
class LiveSampleCollector final {
public:
 using Changed = std::function<void(LiveCollectionState)>;
 explicit LiveSampleCollector(Changed = {});
 ~LiveSampleCollector();
 void Configure(std::optional<LiveSampleDestination>, std::string error = {}, std::function<void()> revalidate = {});
 void PrepareStart();
 void ResolveDestination();
 void Reject(std::string_view reason);
 static void RequireCatalog(const ml::runtime::AnalysisCatalog&);
 void Start(const ml::runtime::AnalysisCatalog&);
 void Stop() noexcept;
 void Shutdown() noexcept;
 [[nodiscard]] bool active() const;
 [[nodiscard]] bool WaitForCredit(std::stop_token);
 void Complete(const std::shared_ptr<const LiveDetectionCompletion>&);
 [[nodiscard]] LiveSampleIdentity Keep(std::shared_ptr<const LiveDetectionCompletion>, std::shared_ptr<const LiveFrameDecisions>);
 [[nodiscard]] std::optional<LiveSampleIdentity> Find(const std::shared_ptr<const LiveDetectionCompletion>&) const;
 [[nodiscard]] LiveCollectionState state() const;

private:
 class Impl;
 std::unique_ptr<Impl> impl_;
};
}  // namespace mmltk::backend::media::live
