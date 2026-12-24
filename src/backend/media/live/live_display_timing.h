#pragma once
#include "live_capture.h"
#include "live_performance_window.h"
#include "src/backend/media/capture/capture_types.h"
#include <array>
#include <cstdint>
namespace mmltk::backend::media::live::performance {
// Scalar observations only. No image or lease survives the receiver commit here.
class DisplayTiming final {
public:
 struct Product {
  capture::SourceArrival arrival{};
  std::uint64_t revision{}, product_ns{}, model_generation{}, produced_ns{}, peer{};
 };
 struct DetectorEnd {
  std::uint64_t ns;
  bool estimated;
 };
 void reset_processing() noexcept;
 bool retire_peer(std::uint64_t now) noexcept;
 void committed(Product product, DetectorEnd detector = {}, bool following = true) noexcept;
 bool presented(const LiveTiming&, const LivePresentationFeedback&, std::uint64_t now) noexcept;
 void merge(LivePerformance&) const noexcept;

private:
 struct Commit {
  Product product{};
  std::uint64_t generation{}, detector_end{};
  bool pending_model_proof{};
 };
 struct Screen {
  std::uint64_t generation{};
  double screen_ms{}, age_ms{};
  bool estimated{};
 };
 struct Source {
  capture::SourceArrival arrival{};
  std::uint64_t post_generation{};
  Screen screen{};
 };
 struct Display {
  std::uint64_t ordinal{}, texture{};
  Screen observation{};
 } current_;
 struct AnalyzedWindow {
  std::uint64_t epoch{}, model{};
 };
 void mark_loss(std::uint64_t first, std::uint64_t last, std::uint64_t now) noexcept;
 std::array<Commit, 128> products_{};
 std::array<Source, 128> sources_{};
 std::array<AnalyzedWindow, 2> analyzed_windows_{};
 std::array<std::uint64_t, 2> lost_{};
 TimedMeasurement post_, source_to_product_, screen_, source_to_display_;
 std::uint64_t last_failure_texture_{}, uncertain_after_texture_{}, generation_{1}, barrier_ns_{}, last_display_ns_{};
 std::uint32_t current_surface_{}, hidden_surface_{};
 LivePresentationStatus status_ = LivePresentationStatus::Waiting;
};
}  // namespace mmltk::backend::media::live::performance
