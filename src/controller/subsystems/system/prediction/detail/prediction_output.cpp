#include "prediction_output.h"
#include "controller/subsystems/system/detail/cuda_runtime_resources.h"
#include "prediction_sampling.h"
#include "controller/subsystems/system/detail/rendered_sample.h"
#include "backend/imaging/raster/rendered_image_writer.h"
#include "frameworks/reflection/reflected_field_policy.h"
#include "backend/media/video/video_file_sink.h"
#include "frameworks/gpu/image/image_failure.h"
#include <array>
#include <charconv>
#include <chrono>
#include <random>
#include <stdexcept>
#include <unordered_map>
#include <utility>
#include <string>
#include <vector>

namespace mmltk::controller::detail {
/// Provides context and image stream ownership for saved predictions.
namespace gpu = mmltk::frameworks::gpu;
/// Supplies caption and image encoding operations for selected output.
namespace raster = mmltk::backend::imaging::raster;
/// Defines inference records and supported prediction source kinds.
namespace rfdetr = mmltk::backend::models::rfdetr;
/// Provides full-video media, audio and encoding interfaces.
namespace media = mmltk::backend::media::video;

/// Coordinates sampling, rendering and publication for one prediction output run.
struct PredictionOutput::Impl final {
  /// Determines device placement when no capture context was supplied.
  DirectComputeConfiguration configuration;
  /// Selects source-specific saving rules and output naming.
  rfdetr::PredictSourceKind kind;
  /// Retains the run's output settings, populations and reporting sink.
  PredictionRunOutput options;
  /// Requires both a nonempty output directory and source-specific saving.
  bool enabled = false;
  /// Selects continuous video encoding instead of sampled image output.
  bool full_video = false;
  /// Indicates that class names are available for caption preparation.
  bool catalog_ready = false;
  /// Avoids repeated raster preparation after names have been installed.
  bool captions_ready = false;
  /// Names the unfinished video retained on cancellation or failure.
  std::filesystem::path partial_path;
  /// Names the video published after successful encoding.
  std::filesystem::path completed_path;
  /// Draws uniform sample choices from an optional reproducible seed.
  std::mt19937_64 random;
  /// Encodes rendered still images when full-video output is disabled.
  raster::RenderedImageWriter::PngEncoder png_encoder;
  /// Selects saved processing ordinals for a known compiled population.
  std::optional<PredictionSelection> selection;
  /// Number of compiled samples required for successful output completion.
  std::uint64_t expected_samples = 0;
  /// Advances once per compiled input in processing order, sharing the latest decision between
  /// demand and delivery.
  std::uint64_t processing_ordinal = 0;
  /// Maintains uniform sample choices for a video of unknown duration.
  std::optional<PredictionReservoir> reservoir;
  /// Caches the most recently evaluated source index, initially negative one.
  std::int64_t decided = -1;
  /// Identifies the selected output position or absence of demand.
  std::optional<std::uint64_t> slot;
  /// Maps reservoir positions to their currently published PNG paths.
  std::unordered_map<std::uint64_t, std::filesystem::path> slots;
  /// Defers replacement until the new image has flushed successfully.
  std::optional<std::uint64_t> pending_slot;
  /// Retains dependent rendering resources when CUDA recovery fails.
  std::shared_ptr<gpu::TerminalCudaRetirementOwner> retirement =
      std::make_shared<gpu::TerminalCudaRetirementOwner>(7U);
  /// Shares the supplied capture context or an output-specific context created on demand.
  std::optional<gpu::DeviceContext> context;
  /// Recycles frame storage used to render selected outputs.
  std::unique_ptr<PredictionPreviewPool> pool;
  /// Owns reusable drawing, caption and PNG resources.
  RenderedSample rendered;
  /// Orders GPU consumption of frames by the full-video encoder.
  std::unique_ptr<gpu::ImageStream> encode_stream;
  /// Owns the partial video until completion or explicit partial closure.
  std::unique_ptr<media::VideoFileSink> video;
  /// Keeps the run's class metadata alive during rendering.
  std::shared_ptr<const mmltk::backend::data::catalog::ClassCatalog> catalog;
  /// Bounds prediction category indices for caption generation.
  int classes = 0;
  /// Selects named foreground categories or numbered raw model slots.
  bool foreground = false;
  /// Stores caption names until the raster has prepared them.
  std::vector<std::string> names;
  /// Owns per-detection label text through the draw.
  std::vector<std::array<char, 32>> suffixes;
  /// Tracks published sample counts, recent paths and video status.
  contracts::WorkflowOutputFacts facts;
  /// Monotonic time of the most recent saving progress report.
  std::chrono::steady_clock::time_point last_publication{};

  /// Validates enabled saving options and selects the sampling or full-video strategy.
  Impl(DirectComputeConfiguration config, rfdetr::PredictSourceKind source,
       PredictionRunOutput requested, std::optional<gpu::DeviceContext> capture,
       raster::RenderedImageWriter::PngEncoder encoder, std::optional<std::uint64_t> seed)
      : configuration(std::move(config)),
        kind(source),
        options(std::move(requested)),
        context(std::move(capture)) {
    png_encoder = std::move(encoder);
    const auto& saving = options.saving;
    enabled = !options.directory.empty() &&
              (kind == rfdetr::PredictSourceKind::CompiledDataset ? saving.compiled_enabled
               : kind == rfdetr::PredictSourceKind::VideoFile     ? saving.video_enabled
                                                                  : saving.single_enabled);
    facts.directory = options.directory.string();
    if (!enabled)
      return;
    full_video = kind == rfdetr::PredictSourceKind::VideoFile &&
                 saving.video_mode == contracts::PredictionVideoSaving::Full;
    if (full_video) {
      partial_path = options.directory / "prediction.partial.mkv";
      completed_path = options.directory / "prediction.mkv";
    }
    const auto seed_random = [&] {
      if (seed)
        random.seed(*seed);
      else {
        std::random_device entropy;
        random.seed((static_cast<std::uint64_t>(entropy()) << 32U) | entropy());
      }
    };
    if (mmltk::frameworks::reflection::validate_reflected_fields(saving) ||
        mmltk::frameworks::reflection::validate_reflected_fields(options.preview))
      throw std::invalid_argument("invalid prediction saving options");
    if (kind == rfdetr::PredictSourceKind::CompiledDataset) {
      const auto count = PredictionSelection::RequestedCount(options.population, saving);
      const auto population =
          options.processing_population ? options.processing_population : options.population;
      if (count < population)
        seed_random();
      selection.emplace(population, count, random);
      expected_samples = count;
    }
    if (kind == rfdetr::PredictSourceKind::VideoFile &&
        saving.video_mode == contracts::PredictionVideoSaving::Samples) {
      seed_random();
      reservoir.emplace(saving.video_samples);
    }
    if (kind != rfdetr::PredictSourceKind::VideoFile || reservoir)
      facts.samples_directory =
          (kind == rfdetr::PredictSourceKind::ImageFiles ? options.directory
                                                         : options.directory / "samples")
              .string();
  }

  /// Prepares caption names once both the catalog and raster are ready.
  void PrepareCaptions() {
    if (!captions_ready && rendered.HasRaster() && catalog_ready) {
      if (!names.empty())
        rendered.Prepare(names);
      captions_ready = true;
    }
  }

  /// Lazily creates device resources and the writer required by the selected format.
  void Ensure() {
    if (!context) {
      if (!configuration.execution)
        throw std::runtime_error("prediction output has no admitted device");
      context.emplace(CreatePredictionPreviewContext(*configuration.execution, retirement));
    }
    const auto execution = *context->execution();
    if (!pool)
      pool = std::make_unique<PredictionPreviewPool>(
          execution, *context, PredictionPreviewPool::TransferOperations{}, retirement);
    rendered.EnsureReceiver(*context);
    if (full_video && !encode_stream)
      encode_stream = std::make_unique<gpu::ImageStream>(*context);
    rendered.EnsureRaster(*context, full_video ? nullptr : &png_encoder);
    PrepareCaptions();
  }

  /// Reports output facts at most once per 100 milliseconds unless forced.
  void Publish(bool force = false) {
    const auto now = std::chrono::steady_clock::now();
    if (!force && now - last_publication < std::chrono::milliseconds(100))
      return;
    last_publication = now;
    if (options.progress)
      options.progress(facts);
  }

  /// Completes pending PNG output before replacing a reservoir incumbent or advancing counts.
  void Flush() {
    auto completed = rendered.Flush();
    if (completed.empty())
      return;
    if (pending_slot) {
      auto found = slots.find(*pending_slot);
      if (found != slots.end()) {
        // Replacement publication is already complete. A write failure never
        // removes the incumbent, and no later queued writer can own this slot.
        std::filesystem::remove(found->second);
        found->second = completed;
      } else {
        slots.emplace(*pending_slot, completed);
        ++facts.completed_samples;
      }
      pending_slot.reset();
    } else
      ++facts.completed_samples;
    facts.recent_sample = completed.string();
    Publish();
  }

  /// Composites labels and overlays, then queues a PNG or writes a timed video frame whose read
  /// settles before receiver reuse.
  void Draw(const std::shared_ptr<const PredictionPreviewFrame>& raw,
            const rfdetr::PredictionRecord& record, rfdetr::PredictionPixels pixels) {
    Flush();
    rendered.BindContext();
    auto& labels = rendered.labels;
    labels.clear();
    suffixes.clear();
    suffixes.resize(raw->predictions().size());
    labels.reserve(raw->predictions().size());
    std::size_t suffix_index = 0;
    for (const auto& prediction : raw->predictions()) {
      if (!options.preview.labels || prediction.score < options.preview.confidence_threshold)
        continue;
      const auto category = prediction.class_reference;
      if (category < 0 || category >= classes)
        throw std::invalid_argument("prediction caption class is outside its admitted domain");
      auto& suffix = suffixes[suffix_index++];
      char* cursor = suffix.data();
      *cursor++ = ' ';
      if (!foreground) {
        const auto result = std::to_chars(cursor, suffix.data() + suffix.size() - 1U, category);
        if (result.ec != std::errc{})
          throw std::runtime_error("prediction slot caption exceeds its bound");
        cursor = result.ptr;
        *cursor++ = ' ';
      }
      const auto score = std::to_chars(cursor, suffix.data() + suffix.size(), prediction.score);
      if (score.ec != std::errc{})
        throw std::runtime_error("prediction confidence caption exceeds its bound");
      labels.push_back(RenderedSample::Caption(
          prediction, classes, foreground ? static_cast<std::uint32_t>(category) : 0U, false,
          "prediction caption coordinate is invalid",
          {suffix.data(), static_cast<std::size_t>(score.ptr - suffix.data())}));
    }
    auto borrowed =
        rendered.Draw(raw, {pixels.width, pixels.height},
                      PredictionPreviewComposition::Options::Prediction(options.preview));
    if (video) {
      // Composition is settled by publication; the sink settles its read before
      // this receiver-owned output may be reused.
      try {
        video->Write(borrowed.plane(0).plane(), pixels.timing, encode_stream->native_handle());
      } catch (...) {
        encode_stream->RethrowAfterSettlement(std::current_exception());
      }
    } else {
      if (full_video)
        throw std::logic_error("prediction video has not started");
      const auto path =
          kind == rfdetr::PredictSourceKind::ImageFiles ? options.directory / "sample.png"
          : kind == rfdetr::PredictSourceKind::VideoFile
              ? options.directory / "samples" /
                    ("frame-" + std::to_string(record.dataset_index) + ".png")
              : RenderedSample::IndexedPath(options.directory / "samples", record.dataset_index);
      rendered.Write(std::move(borrowed), path);
      pending_slot = reservoir ? slot : std::nullopt;
    }
  }
};

PredictionOutput::PredictionOutput(DirectComputeConfiguration config,
                                   rfdetr::PredictSourceKind source, PredictionRunOutput options,
                                   std::optional<gpu::DeviceContext> context,
                                   raster::RenderedImageWriter::PngEncoder encoder,
                                   std::optional<std::uint64_t> seed)
    : impl_(std::make_shared<Impl>(std::move(config), source, std::move(options),
                                   std::move(context), std::move(encoder), seed)) {
}

PredictionOutput::~PredictionOutput() = default;

bool PredictionOutput::Enabled() const noexcept {
  return impl_->enabled;
}

bool PredictionOutput::FullVideo() const noexcept {
  return impl_->full_video;
}

bool PredictionOutput::Wants(std::int64_t index) {
  auto& s = *impl_;
  if (!s.enabled)
    return false;
  if (s.decided == index)
    return s.slot.has_value();
  if (index < 0 || (s.reservoir && index <= s.decided))
    throw std::logic_error("prediction saving received out-of-order source decisions");
  s.decided = index;
  if (s.reservoir)
    s.slot = s.reservoir->Observe(s.random);
  else {
    if (s.selection && static_cast<std::uint64_t>(index) >= s.options.population)
      throw std::out_of_range("prediction source index exceeds admitted dataset");
    // GUI delivery is one image per batch. Demand and completed delivery repeat
    // the same source index; selection advances once in actual processing order.
    s.slot = !s.selection || s.selection->Contains(s.processing_ordinal++)
                 ? std::optional<std::uint64_t>{static_cast<std::uint64_t>(index)}
                 : std::nullopt;
  }
  return s.slot.has_value();
}

int PredictionOutput::Begin(const rfdetr::PredictionRunResult& result) {
  if (impl_->selection && result.source_images != impl_->options.population)
    throw std::runtime_error("prediction dataset population changed after admission");
  auto& s = *impl_;
  if (!result.class_catalog) {
    if (Enabled())
      throw std::invalid_argument("prediction saving class catalog is unavailable");
    return 0;
  }
  s.foreground =
      result.class_domain == mmltk::backend::data::catalog::ClassReferenceDomain::Foreground;
  s.classes = s.foreground ? static_cast<int>(result.class_catalog->size())
                           : result.artifacts.config.num_classes;
  if (!Enabled())
    return s.classes;
  s.catalog = result.class_catalog;
  if (s.foreground)
    for (const auto& name : result.class_catalog->names())
      s.names.push_back(name);
  else
    s.names = {"Raw slot"};
  s.catalog_ready = true;
  if (s.rendered.HasRaster())
    RunWithRetainedCudaContext(impl_, *impl_->retirement, "prediction output CUDA custody", [&] {
      s.rendered.BindContext();
      s.PrepareCaptions();
    });
  return s.classes;
}

void PredictionOutput::Media(const media::VideoMediaInfo& info) {
  if (!FullVideo())
    return;
  RunWithRetainedCudaContext(impl_, *impl_->retirement, "prediction output CUDA custody", [&] {
    impl_->Ensure();
    impl_->rendered.BindContext();
    try {
      impl_->video = std::make_unique<media::VideoFileSink>(
          impl_->partial_path, impl_->completed_path, info, impl_->context->device());
    } catch (...) {
      const auto& partial = impl_->partial_path;
      std::error_code error;
      if (std::filesystem::is_regular_file(partial, error)) {
        impl_->facts.partial_video = partial.string();
        impl_->Publish(true);
      }
      throw;
    }
  });
  impl_->facts.partial_video = impl_->partial_path.string();
  impl_->Publish(true);
}

void PredictionOutput::Audio(const media::VideoAudioPacket& packet) {
  if (impl_->video)
    impl_->video->Audio(packet);
}

std::shared_ptr<const PredictionPreviewFrame> PredictionOutput::Capture(
    const rfdetr::PredictionRecord& record, rfdetr::PredictionPixels pixels,
    const mmltk::backend::ml::runtime::AnalysisAnnotationStorage& annotations) {
  if (!Wants(record.dataset_index))
    return {};
  if (!pixels.preview_failure.empty())
    throw std::runtime_error("prediction saving pixels unavailable: " +
                             std::string(pixels.preview_failure));
  std::shared_ptr<const PredictionPreviewFrame> raw;
  RunWithRetainedCudaContext(impl_, *impl_->retirement, "prediction output CUDA custody", [&] {
    impl_->Ensure();
    raw = impl_->pool->Capture(pixels, record.detections, annotations, impl_->catalog,
                               impl_->classes, {}, true);
    if (!raw)
      throw std::runtime_error("prediction saving capture capacity exhausted");
    impl_->Draw(raw, record, pixels);
  });
  return raw;
}

void PredictionOutput::Finish(bool success) {
  impl_->Flush();
  if (impl_->video) {
    RunWithRetainedCudaContext(impl_, *impl_->retirement, "prediction output CUDA custody", [&] {
      impl_->rendered.BindContext();
      if (success)
        impl_->video->Complete();
      else
        impl_->video->ClosePartial();
    });
  }
  if (!success) {
    impl_->Publish(true);
    return;
  }
  impl_->Publish(true);
  if (impl_->selection && impl_->facts.completed_samples != impl_->expected_samples)
    throw std::runtime_error("prediction did not deliver every selected sample");
  if (impl_->reservoir && impl_->reservoir->selected() < impl_->options.saving.video_samples)
    throw std::runtime_error("Requested " + std::to_string(impl_->options.saving.video_samples) +
                             " samples; the video contained " +
                             std::to_string(impl_->reservoir->observed()) + " frames. Saved " +
                             std::to_string(impl_->facts.completed_samples) + ".");
  if (impl_->video) {
    impl_->facts.partial_video.clear();
    impl_->facts.artifacts.push_back(impl_->completed_path);
    impl_->Publish(true);
  }
}
}  // namespace mmltk::controller::detail
