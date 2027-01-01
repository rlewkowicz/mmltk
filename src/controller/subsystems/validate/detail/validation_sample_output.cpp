#include "validation_sample_output.h"
#include "validation_capture.h"
#include "controller/contracts/application_boundary.h"
#include "controller/subsystems/system/detail/cuda_runtime_resources.h"
#include "controller/subsystems/system/detail/rendered_sample.h"
#include "frameworks/reflection/reflected_field_policy.h"
#include "backend/imaging/raster/rendered_image_writer.h"
#include "frameworks/gpu/image/image_failure.h"
#include <algorithm>
#include <array>
#include <cstddef>
#include <exception>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

namespace mmltk::controller::detail {
/// Provides isolated GPU contexts and terminal retention for sample encoding.
namespace gpu = mmltk::frameworks::gpu;
/// Names the validation sample types and selection capacity.
namespace rfdetr = mmltk::backend::models::rfdetr;
/// Supplies rendered image and caption primitives for validation PNGs.
namespace raster = mmltk::backend::imaging::raster;

namespace {
/// Reserves one potential index buffer retirement per raw sample slot.
constexpr std::size_t kBorrowedIndexBuffers = kValidationRawCapacity;
/// Allows six host buffer retirements for each of three prediction sessions.
constexpr std::size_t kSessionHostBuffers = 3U * 6U;
/// Reserves two custody entries for outstanding source operations.
constexpr std::size_t kSourceClaims = 2U;
/// Provides three retention slots for output context ownership.
constexpr std::size_t kOutputContextClaims = 3U;
/// Covers two simultaneous allocation replacement dependencies.
constexpr std::size_t kGrowthClaims = 2U;
/// Budgets terminal retention for samples, imports, session buffers and growth.
constexpr std::size_t kOutputRetirementCapacity = kValidationRawCapacity + kBorrowedIndexBuffers +
                                                  kSessionHostBuffers + kSourceClaims +
                                                  kOutputContextClaims + kGrowthClaims;
}  // namespace

/// Owns receiver, selection and incremental PNG publication for a validation run.
class ValidationSampleOutput::Impl final {
public:
  /// Captures output configuration, publication sink, encoder and context safety dependencies.
  Impl(DirectComputeConfiguration configuration, VisualDeviceSettings visual,
       ComputeArtifactSink published, raster::RenderedImageWriter::PngEncoder encoder,
       std::shared_ptr<gpu::TerminalCudaRetirementOwner> retirement,
       gpu::CudaContextApi context_api)
      : configuration_(std::move(configuration)),
        visual_(visual),
        published_(std::move(published)),
        encoder_(std::move(encoder)),
        fixed_receiver_(visual.valid()),
        retirement_(std::move(retirement)),
        context_api_(context_api) {}

  /// Lazily provisions the preview pool on a fixed receiver or the selected compute GPU.
  void Ensure() {
    if (pool_)
      return;
    const auto execution = context_ ? *context_->execution()
                           : visual_.valid()
                               ? resolve_visual_device_execution(visual_)
                               : configuration_.execution.value_or(gpu::DeviceExecution{});
    if (execution.device < 0)
      throw std::runtime_error("validation sample output has no compute device");
    if (!context_)
      context_.emplace(CreatePredictionPreviewContext(execution, retirement_));
    pool_ = std::make_unique<PredictionPreviewPool>(
        execution, *context_,
        PredictionPreviewPool::TransferOperations{.context_api = context_api_}, retirement_,
        kValidationRawCapacity);
  }

  /// Drains the pending PNG and reports only completed output paths.
  void Flush() {
    const auto completed = rendered_.Flush();
    if (!completed.empty() && published_)
      published_(completed);
  }

  /// Settles changed caption data before drawing labels and overlays into the sample image, then
  /// queues its indexed PNG.
  void Draw(const std::shared_ptr<const PredictionPreviewFrame>& raw, VisualExtent extent,
            std::uint32_t index) {
    Flush();
    rendered_.EnsureReceiver(*context_);
    rendered_.BindContext();
    rendered_.EnsureRaster(*context_, &encoder_);
    // Prepare settles changed catalog uploads before any output candidate can
    // publish; Draw batches descriptor upload and painting on its image stream.
    rendered_.Prepare(raw->classes());
    rendered_.labels.clear();
    rendered_.labels.reserve(raw->ground_truth().size() + raw->predictions().size());
    const auto append = [&](auto predictions, bool ground_truth) {
      for (const auto& prediction : predictions) {
        if (!ground_truth && prediction.score < options_.display.confidence_threshold)
          continue;
        const auto category = validation_category(*raw, prediction.class_reference,
                                                  "validation caption category is absent");
        rendered_.labels.push_back(RenderedSample::Caption(
            prediction, raw->class_count(), static_cast<std::uint32_t>(category), ground_truth,
            "validation caption coordinate is not finite and int-representable"));
      }
    };
    const auto& overlays = options_.overlays;
    if (overlays.ground_truth_layer && options_.ground_truth_labels)
      append(raw->ground_truth(), true);
    if (overlays.prediction_layer && options_.prediction_labels)
      append(raw->predictions(), false);
    auto image = rendered_.Draw(raw, extent,
                                PredictionPreviewComposition::Options::Validation(
                                    overlays, options_.display.confidence_threshold));
    rendered_.Write(std::move(image), RenderedSample::IndexedPath(directory_, index));
  }

  /// Provides execution placement for headless sample output.
  DirectComputeConfiguration configuration_;
  /// Selects a dedicated visualization device when available.
  VisualDeviceSettings visual_;
  /// Receives each successfully flushed sample path.
  ComputeArtifactSink published_;
  /// Supplies the PNG encoding operation used by the image writer.
  raster::RenderedImageWriter::PngEncoder encoder_;
  /// Prevents replacing an established visual receiver during compute placement changes.
  bool fixed_receiver_ = false;
  /// Shares failed-resource custody across output stages.
  std::shared_ptr<gpu::TerminalCudaRetirementOwner> retirement_;
  /// Supplies CUDA context switching and recovery callbacks.
  gpu::CudaContextApi context_api_;
  /// Retains the receiver used by captured frames and rendering.
  std::optional<gpu::DeviceContext> context_;
  /// Recycles bounded raw frames for selected validation samples.
  std::unique_ptr<PredictionPreviewPool> pool_;
  /// Owns sample drawing resources and the pending image writer.
  RenderedSample rendered_;
  /// Names the run's sample output directory.
  std::filesystem::path directory_;
  /// Freezes layer choices, label visibility and confidence filtering for saving.
  contracts::ValidationRunPreview options_;
  /// Lists admitted dataset indices in selection order.
  std::array<std::uint32_t, rfdetr::kValidationSampleCapacity> indices_{};
  /// Tracks deliveries to detect duplicate or missing samples.
  std::array<bool, rfdetr::kValidationSampleCapacity> captured_{};
  /// Number of populated entries in the output selection.
  std::size_t count_ = 0;
  /// Preserves the first capture or output failure until finalization.
  std::exception_ptr failure_;
};

ValidationSampleOutput::ValidationSampleOutput(
    DirectComputeConfiguration configuration, VisualDeviceSettings visual,
    ComputeArtifactSink published, raster::RenderedImageWriter::PngEncoder encoder,
    std::shared_ptr<gpu::TerminalCudaRetirementOwner> retirement, gpu::CudaContextApi context_api)
    : retirement_(retirement ? std::move(retirement)
                             : std::make_shared<gpu::TerminalCudaRetirementOwner>(
                                   kOutputRetirementCapacity)),
      impl_(std::make_shared<Impl>(std::move(configuration), visual, std::move(published),
                                   std::move(encoder), retirement_, context_api)) {
}

ValidationSampleOutput::~ValidationSampleOutput() = default;

const std::shared_ptr<gpu::TerminalCudaRetirementOwner>&
ValidationSampleOutput::RetirementAuthority() const noexcept {
  return retirement_;
}

bool ValidationSampleOutput::HasUnsafeCustody() const noexcept {
  return !retirement_->admission_open();
}

void ValidationSampleOutput::Begin(std::filesystem::path directory,
                                   contracts::ValidationRunPreview options,
                                   std::span<const std::uint32_t> indices,
                                   DirectComputeConfiguration configuration) {
  if (indices.size() > rfdetr::kValidationSampleCapacity)
    throw std::invalid_argument("validation sample selection exceeds six");
  if (frameworks::reflection::validate_reflected_fields(options.display))
    throw std::invalid_argument("validation preview confidence must be between zero and one");
  if (HasUnsafeCustody())
    throw contracts::UnavailableError("validation output CUDA custody is unproved");
  impl_->Flush();
  if (HasUnsafeCustody())
    throw contracts::UnavailableError("validation output CUDA custody is unproved");
  if (!impl_->fixed_receiver_ && impl_->context_ && configuration.execution &&
      impl_->configuration_.execution != configuration.execution) {
    // Frames share their context and retirement owner independently of the pool.
    // Flush above settles the previous writer before replacing this headless group.
    impl_ = std::make_shared<Impl>(configuration, impl_->visual_, impl_->published_,
                                   impl_->encoder_, retirement_, impl_->context_api_);
    if (HasUnsafeCustody())
      throw contracts::UnavailableError("validation output CUDA custody is unproved");
  }
  if (configuration.execution)
    impl_->configuration_ = std::move(configuration);
  impl_->directory_ = std::move(directory) / "samples";
  impl_->options_ = options;
  impl_->count_ = indices.size();
  for (std::size_t index = 0; index < indices.size(); ++index)
    if (std::find(indices.begin(), indices.begin() + index, indices[index]) !=
        indices.begin() + index)
      throw std::invalid_argument("validation selected a duplicate sample");
  std::ranges::copy(indices, impl_->indices_.begin());
  impl_->captured_.fill(false);
  impl_->failure_ = {};
}

void ValidationSampleOutput::UseCaptureContext(gpu::DeviceContext context) {
  if (impl_->context_ && *impl_->context_ != context)
    throw std::logic_error("validation capture context changed while output is retained");
  impl_->context_ = std::move(context);
  impl_->fixed_receiver_ = true;
}

std::shared_ptr<const PredictionPreviewFrame> ValidationSampleOutput::Capture(
    rfdetr::ValidationSampleView& sample) {
  if (HasUnsafeCustody())
    throw contracts::UnavailableError("validation output CUDA custody is unproved");
  const auto end = impl_->indices_.begin() + impl_->count_;
  const auto found = std::find(impl_->indices_.begin(), end, sample.prediction.dataset_index);
  if (found == end)
    throw std::logic_error("validation delivered an unselected sample");
  const auto slot = static_cast<std::size_t>(found - impl_->indices_.begin());
  if (impl_->captured_[slot])
    throw std::logic_error("validation delivered a sample twice");
  impl_->captured_[slot] = true;
  std::shared_ptr<const PredictionPreviewFrame> raw;
  try {
    if (!sample.pixels.preview_failure.empty())
      throw std::runtime_error("validation sample pixels unavailable: " +
                               std::string(sample.pixels.preview_failure));
    const auto capture = prepare_validation_capture(sample);
    impl_->Ensure();
    raw = capture(*impl_->pool_);
    if (!raw)
      throw std::runtime_error("validation sample capture capacity is exhausted");
    if (!impl_->failure_) {
      RunWithRetainedCudaContext(
          impl_, *impl_->retirement_, "validation rendered output custody", [&] {
            impl_->Draw(raw, {sample.pixels.width, sample.pixels.height},
                        static_cast<std::uint32_t>(sample.prediction.dataset_index));
          });
    }
  } catch (const mmltk::backend::ml::runtime::CudaOperationError&) {
    throw;
  } catch (...) {
    if (!impl_->failure_)
      impl_->failure_ = std::current_exception();
  }
  return raw;
}

void ValidationSampleOutput::Finish(bool require_complete) {
  try {
    impl_->Flush();
  } catch (...) {
    if (!impl_->failure_)
      impl_->failure_ = std::current_exception();
  }
  if (impl_->failure_)
    std::rethrow_exception(impl_->failure_);
  if (require_complete &&
      !std::all_of(impl_->captured_.begin(), impl_->captured_.begin() + impl_->count_,
                   [](bool value) { return value; }))
    throw std::runtime_error("validation did not deliver every selected sample");
}
}  // namespace mmltk::controller::detail
