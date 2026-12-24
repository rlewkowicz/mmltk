#include "live_detection_completion.h"
#include "detail/analysis_frame.h"
#include <utility>
namespace mmltk::backend::media::live {
namespace {
struct SourceRead {
 DeviceFrameLease pixels;
 std::shared_ptr<LiveCudaReleaseStatus> release;
 void Quarantine() noexcept { release->record(cudaErrorUnknown); }
};
}  // namespace
LiveDetectionCompletion::LiveDetectionCompletion(DeviceFrameLease pixels, std::shared_ptr<const std::vector<ml::runtime::AnalysisAnnotationStorage>> annotations,
 std::shared_ptr<const LiveAnalysisOrigin> origin, std::uint64_t generation, ml::runtime::AnalysisCatalog catalog)
    : pixels_(std::move(pixels)), annotations_(std::move(annotations)), origin_(std::move(origin)), generation_(generation), catalog_(std::move(catalog)) {}
LiveFrameId LiveDetectionCompletion::frame() const noexcept { return pixels_->frame; }
LiveFrameId LiveDetectionCompletion::capture_frame() const noexcept { return {pixels_->capture_identity.session, pixels_->capture_sequence}; }
capture::SourceArrival LiveDetectionCompletion::arrival() const noexcept { return pixels_->arrival; }
std::uint64_t LiveDetectionCompletion::produced_ns() const noexcept { return pixels_->produced_ns; }
const LiveFrameGeometry& LiveDetectionCompletion::capture() const noexcept { return pixels_->capture; }
const frameworks::gpu::DeviceExecution& LiveDetectionCompletion::execution() const noexcept { return origin_->execution; }
imaging::raster::AssistImage LiveDetectionCompletion::image() const {
 const auto& source = *pixels_;
 return {
  reinterpret_cast<const std::uint8_t*>(source.pixels), source.pitch_bytes, source.remaining_bytes(), {source.width, source.height}, {0, 0, source.width, source.height},
  source.clean_order == frameworks::gpu::SourceChannels::Rgb ? imaging::raster::AssistPixelFormat::Rgb8 : imaging::raster::AssistPixelFormat::Bgr8, origin_->device,
  reinterpret_cast<std::uintptr_t>(source.ready), imaging::raster::AssistLease::Read<SourceRead>(pixels_, origin_->release)
 };
}
}  // namespace mmltk::backend::media::live
