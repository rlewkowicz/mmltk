#include "live_held_renderer.h"
#include "frameworks/gpu/image/device_context.h"
#include "frameworks/gpu/image/image_buffer.h"
#include "frameworks/gpu/image/image_failure.h"
#include "frameworks/gpu/image/image_types.h"
#include "frameworks/gpu/image/image_source_binding.h"
#include "live_skeleton_drawing.h"
#include "detail/live_instance_drawing.h"
#include "decision/live_decision_worker.h"
#include "frameworks/gpu/cuda/cuda_error.h"
#include "frameworks/gpu/cuda/cuda_context_scope.h"
#include <optional>
#include <utility>

namespace mmltk::backend::media::live {
/// Keeps source-device context and drawing state together through context restoration.
struct LiveHeldRenderer::Resources {
  /// Groups held-frame evaluation and raster resources bound to one analysis origin.
  struct Drawing {
    /// Initialize decision evaluation on the selected source's execution placement.
    explicit Drawing(const LiveAnalysisOrigin& source)
        : evaluator(source.device, source.execution, source.release) {}

    /// Lazily owns the stream used to draw outside the receiver's context.
    std::optional<gpu::ImageStream> stream;
    /// Retains intermediate clean and semantic planes for cross-context transfer.
    std::optional<gpu::ImageProductBuffer> image;
    /// Reevaluates policy while preserving the tracking geometry shown during paced Hold.
    LiveDecisionWorker evaluator;
    /// Reuses packed instance geometry for held-frame redraws.
    LiveInstanceDrawing instances;
    /// Retains projected joint geometry for repeated held-frame display.
    LiveSkeletonDrawing skeletons;
    /// Keeps the exact input and edits alive until drawing settles or enters terminal custody.
    std::shared_ptr<LiveAnalyzedInput> submitting;
  };

  /// Bind a primary interoperability context and construct drawing state from the retained origin.
  explicit Resources(std::shared_ptr<const LiveAnalysisOrigin> source)
      : origin(std::move(source)),
        context(origin->device, gpu::cuda_image_copy_backend(),
                gpu::DeviceContextMode::PrimaryInterop, -1, origin->execution),
        drawing(std::in_place, *origin) {}

  /// Preserves policy resolution and cleanup reporting until context restoration.
  std::shared_ptr<const LiveAnalysisOrigin> origin;
  /// Owns the original device binding used for held drawing and release.
  gpu::DeviceContext context;
  /// Allows drawing resources to retire before leaving their origin context.
  std::optional<Drawing> drawing;
};

LiveHeldRenderer::~LiveHeldRenderer() noexcept {
  Release();
}

bool LiveHeldRenderer::Close() noexcept {
  Release();
  return retirement_.owner.admission_open();
}

void LiveHeldRenderer::Quarantine(cudaError_t status) noexcept {
  if (!resources_)
    return;
  resources_->origin->release->record(status);
  std::move(retirement_.lease)
      .Install(gpu::TerminalCudaCustody::Share(std::move(resources_)), status);
}

void LiveHeldRenderer::Release() noexcept {
  if (!resources_)
    return;
  try {
    gpu::CudaContextScope scope({this, [](void* state) noexcept {
                                   static_cast<LiveHeldRenderer*>(state)->Quarantine(
                                       cudaErrorUnknown);
                                 }});
    scope.Run([&] {
      resources_->context.Bind();
      gpu::ensure_cuda_ok(resources_->drawing->instances.Release(),
                          "release held Live display indices");
      if (!resources_->drawing->skeletons.Release())
        throw std::runtime_error("release held Live skeletons");
      // Drawing destructors use the origin binding. Its context and failure
      // authority remain owned until the caller stack has been restored.
      resources_->drawing.reset();
    });
    resources_.reset();
  } catch (...) {
    Quarantine(cudaErrorUnknown);
  }
}

void LiveHeldRenderer::Render(gpu::SystemImageRuntime& receiver,
                              gpu::SystemImageRuntime::OutputCandidate& candidate,
                              const LiveAnalysisProduct& selected, LiveAnalysisProduct& result,
                              std::shared_ptr<const LivePolicyRead> policy, LiveViewRequest request,
                              LiveDisplaySettings display, std::stop_token stop) {
  const auto& original = selected.rendering_;
  if (!original || !original->completion || !original->origin() || !original->origin()->policies ||
      !original->source() || !original->completion->candidates() || !original->decisions)
    throw std::invalid_argument("Selected Live source has no retained decision input");
  const auto& origin = original->origin();
  if (!retirement_.owner.admission_open() || origin->release->status() != cudaSuccess)
    throw std::invalid_argument("Selected Live producer is unavailable");
  if (resources_ && resources_->origin != origin)
    Release();
  if (!retirement_.owner.admission_open())
    throw gpu::CudaContextFailure(true);
  gpu::CudaContextScope scope({this, [](void* state) noexcept {
                                 static_cast<LiveHeldRenderer*>(state)->Quarantine(
                                     cudaErrorUnknown);
                               }});
  scope.Run([&] {
    if (!resources_)
      resources_ = std::make_shared<Resources>(origin);
    const auto& context = resources_->context;
    auto& r = *resources_->drawing;
    const bool direct = receiver.SharesCudaContext(context);
    try {
      context.Bind();
    } catch (...) {
      Quarantine(cudaErrorUnknown);
      throw gpu::ImageStreamExecutionFailure(std::current_exception());
    }
    bool fallback_submitted = false;
    r.submitting = std::make_shared<LiveAnalyzedInput>(*original);
    try {
      auto& input = *r.submitting;
      input.display = display;
      // A paced Hold freezes the centered geometry that was actually shown.
      // The original completion still holds the fresh unpaced sample decision.
      if (!input.held_tracking && (original->pacing.frames || original->pacing.requested_frames))
        input.held_tracking = original->decisions;
      r.evaluator.Evaluate(input, std::move(policy), stop, request, input.held_tracking.get());
      if (stop.stop_requested())
        throw std::invalid_argument("Held Live render cancelled");
      r.instances.Prepare(input);
      result.Bind(r.submitting);
      const auto& source = *input.source();
      if (source.source) {
        if (!direct)
          throw std::runtime_error("held direct source requires the admitted CUDA device");
        candidate.BindSource(LiveInstanceDrawing::RetainSource(input.source()));
      }
      const auto draw = [&](auto clean, auto semantic, auto stream) {
        gpu::ensure_cuda_ok(r.instances.Enqueue(input, clean.data, clean.descriptor.pitch_bytes,
                                                semantic.data, semantic.descriptor.pitch_bytes,
                                                reinterpret_cast<cudaStream_t>(stream)),
                            "render held Live decisions");
        if (input.manual)
          gpu::ensure_cuda_ok(
              LiveInstanceDrawing::DrawManual(source, input.manual->view, semantic.data,
                                              semantic.descriptor.pitch_bytes,
                                              reinterpret_cast<cudaStream_t>(stream)),
              "render retained Live manual overlay");
        r.skeletons.Draw(semantic, stream, result, display);
      };
      if (direct) {
        receiver.PublishRetained(candidate, source.width, source.height, draw);
      } else {
        if (!r.stream)
          r.stream.emplace(context);
        if (!r.image)
          r.image.emplace(context, gpu::ImageProductLayout::CleanAndSemantic);
        fallback_submitted = true;
        r.image->Publish(*r.stream, source.width, source.height, draw);
        r.stream->Synchronize();
      }
    } catch (const gpu::ImageStreamExecutionFailure&) {
      Quarantine(cudaErrorUnknown);
      throw;
    } catch (const gpu::CudaContextFailure&) {
      Quarantine(cudaErrorUnknown);
      throw;
    } catch (...) {
      auto failure = std::current_exception();
      try {
        std::rethrow_exception(failure);
      } catch (const gpu::CudaError& error) {
        if (error.shared_failure()) {
          Quarantine(error.status());
          throw;
        }
      } catch (...) {
      }
      if (fallback_submitted) {
        const auto settled = r.stream->Settle();
        if (!settled.completion_reached || settled.failure) {
          Quarantine(cudaErrorUnknown);
          throw gpu::ImageStreamExecutionFailure(failure, settled.failure);
        }
      }
      r.submitting.reset();
      std::rethrow_exception(failure);
    }
    r.submitting.reset();
    if (!direct) {
      auto source = r.image->Borrow();
      if (!source.valid())
        throw std::invalid_argument("Held Live render unavailable");
      // CopyFrom owns receiver submission, settlement and any unproved source read.
      try {
        static_cast<void>(receiver.CopyFrom(candidate, std::move(source)));
      } catch (const gpu::CudaContextFailure&) {
        throw;
      } catch (...) {
        // Finalize here so a terminal restoration error follows the receiver's
        // original submission and settlement failures.
        static_cast<void>(scope.Finalize());
        if (scope.terminal())
          throw gpu::ImageStreamExecutionFailure(
              std::current_exception(), std::make_exception_ptr(gpu::CudaContextFailure(true)));
        throw;
      }
    }
  });
}
}  // namespace mmltk::backend::media::live
