#pragma once
#include <cstdint>
#include <memory>
#include <optional>
#include "controller/subsystems/system/compute_runtime.h"
#include "backend/models/rfdetr/contract/workflow_requests.h"
#include "backend/models/rfdetr/inference/prediction_delivery.h"
#include "prediction_preview.h"
#include "backend/imaging/raster/rendered_image_writer.h"
#include "controller/subsystems/system/prediction/prediction_run_output.h"

namespace mmltk::controller::detail {
/// Saves selected prediction products without limiting which inputs undergo inference.
class PredictionOutput final {
public:
  /// Configures source-specific output with optional shared context, PNG encoder and sampling seed.
  PredictionOutput(DirectComputeConfiguration, mmltk::backend::models::rfdetr::PredictSourceKind,
                   PredictionRunOutput, std::optional<mmltk::frameworks::gpu::DeviceContext>,
                   mmltk::backend::imaging::raster::RenderedImageWriter::PngEncoder = {},
                   std::optional<std::uint64_t> seed = {});
  /// Releases the output owner without calling Finish. The caller must finalize the run explicitly.
  ~PredictionOutput();
  /// Reports whether the source has an enabled destination.
  [[nodiscard]] bool Enabled() const noexcept;
  /// Checks whether output requires the entire video and its audio.
  [[nodiscard]] bool FullVideo() const noexcept;
  /// Reuses the latest decision, requires increasing reservoir indices and rejects compiled indices
  /// outside the admitted population.
  [[nodiscard]] bool Wants(std::int64_t index);
  /// Checks the compiled population and returns the class count for preview. A missing catalog
  /// throws when saving and otherwise yields zero.
  int Begin(const mmltk::backend::models::rfdetr::PredictionRunResult&);
  /// Opens partial full-video output and exposes its path if initialization fails after creation.
  void Media(const mmltk::backend::media::video::VideoMediaInfo&);
  /// Forwards an audio packet only when a video sink exists.
  void Audio(const mmltk::backend::media::video::VideoAudioPacket&);
  /// Returns the retained raw frame after rendering selected output, or empty for unselected input.
  /// Missing pixels or exhausted capture capacity throw.
  [[nodiscard]] std::shared_ptr<const PredictionPreviewFrame> Capture(
      const mmltk::backend::models::rfdetr::PredictionRecord&,
      mmltk::backend::models::rfdetr::PredictionPixels,
      const mmltk::backend::ml::runtime::AnalysisAnnotationStorage&);
  /// Flushes output, preserves incomplete video on failure and verifies requested sample counts on
  /// success.
  void Finish(bool success);

private:
  struct Impl;
  /// Allows terminal retention to keep the complete output owner alive after unsafe CUDA work.
  std::shared_ptr<Impl> impl_;
};
}  // namespace mmltk::controller::detail
