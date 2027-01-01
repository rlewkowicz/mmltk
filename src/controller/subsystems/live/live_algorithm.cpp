#include "live_algorithm.h"
#include <utility>
#include "backend/media/live/live_analysis_measurement.h"
#include "backend/media/live/live_types.h"
#include "controller/contracts/application_boundary.h"
#include "frameworks/gpu/cuda/cuda_context_scope.h"
#include "frameworks/gpu/image/image_failure.h"

namespace mmltk::controller {
/// Names the Live product and policy types exchanged during capture.
namespace live = backend::media::live;

std::string describe_capture_status(const backend::media::capture::Status& status) {
  if (status.ok())
    return {};
  return status.message + " (status " + std::to_string(std::to_underlying(status.code)) + ")";
}

std::string describe_capture_stop(const LiveStopResult& stopped) {
  auto detail = describe_capture_status(stopped.operation);
  const auto retirement = describe_capture_status(stopped.retirement);
  if (!retirement.empty() && detail != retirement) {
    if (!detail.empty())
      detail += "; ";
    detail += retirement;
  }
  return detail;
}

bool LiveAlgorithm::Capture(frameworks::gpu::SystemImageRuntime& runtime,
                            frameworks::gpu::SystemImageRuntime::OutputCandidate& candidate,
                            const LiveOutputGeometry& output, live::LiveAnalysisProduct& analysis,
                            std::exception_ptr& render_refusal, std::stop_token stop) {
  live::LiveCompositeOutputLease read;
  render_refusal = {};
  bool captured = false;
  const auto previous = candidate.transparent_semantic();
  frameworks::gpu::ImagePlaneView transparent{};
  try {
    if (output.binding.typed())
      candidate.BindSource(output.binding);
    if (auto observer = live::performance::AnalysisMeasurement::read_observer(
            output.arrival, output.model_generation, output.binding))
      candidate.ObserveRelease(std::move(observer));
    runtime.PublishRetained(candidate, output.extent.width, output.extent.height,
                            [&](auto target, auto semantic, auto stream) {
                              const bool already_transparent =
                                  previous.valid() && previous.allocation == semantic.allocation &&
                                  previous.descriptor.width >= semantic.descriptor.width &&
                                  previous.descriptor.height >= semantic.descriptor.height;
                              captured = EnqueueCapture(target, semantic, stream, read, analysis,
                                                        stop, already_transparent);
                              if (captured && read && read.view().semantic_transparent)
                                transparent = semantic;
                              if (captured && !output.capture.preview) {
                                try {
                                  if (RenderAnalysis(semantic, stream, analysis, output.display))
                                    transparent = {};
                                } catch (const std::invalid_argument&) {
                                  render_refusal = std::current_exception();
                                  throw;
                                }
                              }
                            });
  } catch (const frameworks::gpu::ImageStreamExecutionFailure&) {
    throw;
  } catch (const frameworks::gpu::CudaContextFailure&) {
    throw;
  } catch (...) {
    // PublishRetained rethrows the submission error after proving physical completion.
    std::move(read).Complete();
    if (std::current_exception() == render_refusal)
      return captured;
    throw;
  }
  std::move(read).Complete();
  if (transparent.valid())
    candidate.RememberTransparentSemantic(transparent);
  return captured;
}

void LiveAlgorithm::Start(const LiveCaptureStart& request,
                          std::shared_ptr<const LiveAnalysisConfiguration> analysis,
                          std::stop_token stop) {
  if (capture_open_ || !stopped_.retirement.ok())
    throw std::logic_error("Live capture has outstanding custody");
  stopped_ = {};
  stopped_by_retirement_ = false;
  capture_open_ = true;
  OpenCapture(request, std::move(analysis), stop);
}

const LiveStopResult& LiveAlgorithm::Stop() noexcept {
  if (std::exchange(capture_open_, false))
    stopped_ = CloseCapture();
  return stopped_;
}

void LiveAlgorithm::StopIngress() noexcept {
  if (capture_open_) {
    stopped_by_retirement_ = true;
    static_cast<void>(Stop());
  }
}

LiveAlgorithm::Release LiveAlgorithm::ReleaseResources() noexcept {
  auto released = ReleaseReceiverResources();
  try {
    if (assist_workspace_)
      assist_workspace_->Wait();
  } catch (...) {
    released.all_released = false;
    released.failure =
        frameworks::gpu::combine_image_failures(released.failure, std::current_exception());
  }
  assist_workspace_.reset();
  assist_context_ = {};
  if (!stopped_.retirement.ok() || (stopped_by_retirement_ && !stopped_.operation.ok())) {
    released.all_released = released.all_released && stopped_.retirement.ok();
    try {
      throw std::runtime_error(describe_capture_stop(stopped_));
    } catch (...) {
      released.failure =
          frameworks::gpu::combine_image_failures(released.failure, std::current_exception());
    }
  }
  return released;
}

LiveAssistClickResult LiveAlgorithm::PickAssist(
    const LiveAssistClick& click, const live::LiveAssistLayer& layer,
    const live::LiveSpatialBinding& binding, frameworks::gpu::BorrowedImageProductReadView image,
    std::span<const backend::imaging::raster::AssistInstance> detections, std::stop_token stop) {
  /// Provides the raster workspace and sampling types for Live assist.
  namespace raster = backend::imaging::raster;
  if (!image.valid())
    throw contracts::BusyError("Live assist image expired");
  auto context = image.plane(0).context();
  if (!assist_workspace_ || assist_context_ != context) {
    assist_workspace_ = std::make_unique<raster::ImageAssistWorkspace>(context);
    assist_context_ = context;
  }
  LiveAssistClickResult result{.request = click};
  const auto frame =
      assist_workspace_->Bind(raster::AssistImage::FromCompletedClean(std::move(image)));
  try {
    if (!click.seed)
      result.swatch = assist_workspace_->Pick(frame, click.x, click.y);
    else {
      const auto domain = layer.sampled_domain(binding);
      raster::AssistLayer selected{layer.enabled ? &layer.recipe : nullptr, domain, 1, false,
                                   layer.outside_domain};
      if (layer.detection_domain)
        selected.detections = detections;
      result.eligible =
          assist_workspace_->EligibleSeed(frame, selected, click.x, click.y, click.shape, stop);
      if (!result.eligible)
        result.detail = "Seed is outside eligible connected support";
    }
  } catch (...) {
    assist_workspace_->ReleaseFrame(frame);
    throw;
  }
  assist_workspace_->ReleaseFrame(frame);
  return result;
}
}  // namespace mmltk::controller
