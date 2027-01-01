#include "frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include "controller/presentation/visual/annotation_palette.h"
#include "controller/contracts/workflow/source_selection.h"
#include "backend/models/rfdetr/inference/prediction_delivery.h"
#include "predict_system.h"
#include <cuda_runtime_api.h>
#include <cmath>
#include <atomic>
#include <exception>
#include <expected>
#include <limits>
#include <mutex>
#include <meta>
#include <stdexcept>
#include <utility>
#include "controller/subsystems/system/detail/cuda_runtime_resources.h"
#include "detail/predict_revision.h"
#include "detail/prediction_playback.h"
#include "detail/prediction_preview.h"
#include "detail/prediction_output.h"
#include "detail/prediction_sampling.h"
#include "backend/ml/runtime/backend_factory.h"
#include "common/system/execution_policy.h"
#include "controller/presentation/visual/visual_document.h"
#include "controller/presentation/runtime/visual_runtime_owner.h"
#include "controller/presentation/runtime/visual_diagnostics.h"
#include "controller/presentation/runtime/workspace_input.h"
#include "controller/subsystems/system/compute_intent_materializer.h"
#include "controller/services/training/run_output.h"
#include "controller/runtime/local_run.h"
#include "frameworks/gpu/cuda/cuda_context_scope.h"
#include "frameworks/gpu/image/image_failure.h"
#include "frameworks/gpu/runtime/system_image_runtime.h"
#include "frameworks/reflection/record_projection.h"
#include "frameworks/serialization/reflected_cbor.h"
import mmltk.backend.models.rfdetr.inference.prediction;

namespace mmltk::controller {
namespace {
/// Limits labels to the snapshot bytes left after worst-case scalar fields and failure reporting.
constexpr std::size_t kPredictImageByteBudget = [] consteval {
  std::size_t overhead = contracts::kArtifactErrorCapacity + 1024U;
  mmltk::frameworks::reflection::visit_record_fields<PredictSnapshot>(
      [&]<class Field>(const auto&) {
        if constexpr (std::meta::reflect_constant(Field::pointer) !=
                      std::meta::reflect_constant(&PredictSnapshot::labels))
          overhead += mmltk::frameworks::serialization::reflected_maximum_cbor_bytes<
              typename Field::member_type>();
      });
  if (overhead >= kPredictSnapshotByteBudget)
    throw "Predict scalar snapshot exceeds its metadata budget";
  return kPredictSnapshotByteBudget - overhead;
}();
}  // namespace

/// Coordinates the prediction session, execution configuration and reusable preview captures.
class CudaPredictRuntime::Impl final
    : public detail::CudaSessionRuntimeState<mmltk::backend::models::rfdetr::PredictionSession> {
public:
  /// Initializes session resources and retains their placement for output generation.
  explicit Impl(DirectComputeConfiguration configuration)
      : CudaSessionRuntimeState(configuration), config(std::move(configuration)) {}

  /// Supplies the admitted GPU and CPU placement to prediction saving.
  DirectComputeConfiguration config;
  /// Latches retirement failures for the caller's custody check.
  bool close_failed = false;
  /// Caches receiver slots for delivering optional raw predictions.
  std::unique_ptr<detail::PredictionPreviewPool> preview;
  /// Tracks the context associated with the current receiver pool.
  std::optional<mmltk::frameworks::gpu::DeviceContext> preview_context;
};

CudaPredictRuntime::CudaPredictRuntime(DirectComputeConfiguration configuration,
                                       services::RuntimeDiagnosticTarget diagnostics)
    : diagnostics_(std::move(diagnostics)), impl_(std::make_unique<Impl>(configuration)) {
}

CudaPredictRuntime::~CudaPredictRuntime() = default;

void CudaPredictRuntime::Close() noexcept {
  try {
    impl_->resources.Retire();
    impl_->preview.reset();
    impl_->preview_context.reset();
  } catch (...) {
    impl_->close_failed = true;
  }
}

bool CudaPredictRuntime::HasUnsafeCustody() const noexcept {
  return impl_->resources.HasUnsafeCustody() || impl_->close_failed ||
         impl_->session.HasUnsafeCustody() ||
         (impl_->preview && impl_->preview->HasUnsafeCustody());
}

contracts::ComputeTerminal CudaPredictRuntime::Run(
    mmltk::backend::models::rfdetr::PredictRequest operation, const std::stop_token stop,
    const ComputeProgressSink& progress, const ProductSink& products, const PlaybackGate& gate,
    VisualExtent maximum, const ContextProvider& current_context,
    const PreviewRetirement& retirement, const ComputeArtifactSink& published,
    const PredictionRunOutput& output, std::uint64_t generation, const ExecutionSink& admitted,
    const Evidence& selection) {
  if (!retirement)
    throw std::invalid_argument("prediction preview retirement authority is unavailable");
  if (!retirement->admission_open())
    throw contracts::UnavailableError("prediction receiver custody is unobservable");
  return impl_->resources.Run(
      [this, generation, &progress, &products, &gate, stop, operation, maximum, &current_context,
       &retirement, &published, &output, &admitted,
       &selection](const mmltk::backend::ml::runtime::BorrowedCommandStream stream) mutable {
        if (operation.device_id != impl_->resources.device())
          throw std::invalid_argument("prediction device disagrees with admitted execution");
        diagnostics_.EmitGpuExecution(contracts::DiagnosticOwner::Prediction, "predict", generation,
                                      impl_->resources.device());
        std::shared_ptr<const mmltk::backend::data::catalog::ClassCatalog> classes;
        int class_count = 0;
        std::uint64_t sequence = 0U;
        detail::PredictionOutput media(impl_->config, operation.source_kind, output,
                                       current_context ? current_context() : std::nullopt);
        const bool full_video = media.FullVideo();
        /// Initializes full-video output from decoded media properties.
        using MediaBegin = std::function<void(const mmltk::backend::media::video::VideoMediaInfo&)>;
        /// Forwards decoded audio packets into the active video output.
        using AudioDelivery =
            std::function<void(const mmltk::backend::media::video::VideoAudioPacket&)>;
        std::unique_ptr<mmltk::backend::models::rfdetr::PredictionJsonWriter> json;
        if (operation.source_kind != mmltk::backend::models::rfdetr::PredictSourceKind::VideoFile &&
            !operation.output_path.empty())
          json = std::make_unique<mmltk::backend::models::rfdetr::PredictionJsonWriter>(operation);
        mmltk::backend::models::rfdetr::PredictionRunResult result;
        try {
          result = impl_->session.Run(
              operation, stream,
              {
                .selection = selection,
                .stop = stop,
                .source_pixels = static_cast<bool>(products),
                .encoded_masks = static_cast<bool>(json) || static_cast<bool>(products),
                .demand =
                    [&](std::int64_t index) {
                      const bool save = media.Wants(index);
                      return mmltk::backend::models::rfdetr::PredictionDemand{
                        .native_pixels = save, .preview_masks = save && output.preview.masks};
                    },
                .maximum_pixel_width = maximum.width,
                .maximum_pixel_height = maximum.height,
                .before_source = gate.admission,
                .before_frame = gate.frame,
                .media_begin = full_video ? MediaBegin{[&](const auto& info) { media.Media(info); }}
                                          : MediaBegin{},
                .audio = full_video
                             ? AudioDelivery{[&](const auto& packet) { media.Audio(packet); }}
                             : AudioDelivery{},
                .begin =
                    [&](const auto& summary) {
                      if (admitted)
                        admitted(summary.execution, summary.artifacts.deployment);
                      class_count = media.Begin(summary);
                      if (json)
                        json->Begin(summary);
                      if (products) {
                        classes = summary.class_catalog;
                        if (!classes)
                          products(std::unexpected{
                            std::string{"Prediction preview class catalog is unavailable"}});
                      }
                    },
                .completed =
                    [&](const auto& record, const auto pixels, const auto& annotations) {
                      auto saved_raw = media.Capture(record, pixels, annotations);
                      if (json)
                        json->Append(record);
                      if (!products || !classes)
                        return;
                      try {
                        const auto context = current_context ? current_context() : std::nullopt;
                        if (!context) {
                          products(std::unexpected{
                            std::string{"Prediction preview context is recovering"}});
                          return;
                        }
                        if (!retirement->admission_open())
                          throw std::runtime_error(
                              "prediction preview retirement admission is closed");
                        if (!pixels.preview_failure.empty())
                          throw std::runtime_error(std::string{pixels.preview_failure});
                        if (pixels.width > maximum.width || pixels.height > maximum.height)
                          throw std::runtime_error(
                              "Prediction preview exceeds the visual dimensions");
                        if (saved_raw) {
                          products(Product{.extent = {pixels.width, pixels.height},
                                           .raw = std::move(saved_raw),
                                           .image_id = record.image_id,
                                           .source_index = record.dataset_index});
                          return;
                        }
                        if (impl_->preview && impl_->preview->HasUnsafeSourceCustody())
                          throw mmltk::backend::ml::runtime::CudaOperationError{
                            cudaErrorUnknown, "prediction preview source custody"};
                        if (!impl_->preview || impl_->preview_context != context) {
                          auto candidate = std::make_unique<detail::PredictionPreviewPool>(
                              *context->execution(), *context,
                              detail::PredictionPreviewPool::TransferOperations{}, retirement);
                          impl_->preview = std::move(candidate);
                          impl_->preview_context = context;
                        }
                        auto raw = impl_->preview->Capture(pixels, record.detections, annotations,
                                                           classes, class_count);
                        if (raw)
                          products(Product{.extent = {pixels.width, pixels.height},
                                           .raw = std::move(raw),
                                           .image_id = record.image_id,
                                           .source_index = record.dataset_index});
                      } catch (const mmltk::backend::ml::runtime::CudaOperationError&) {
                        throw;
                      } catch (const std::exception& error) {
                        products(std::unexpected{std::string{error.what()}});
                      } catch (...) {
                        products(std::unexpected{
                          std::string{"Prediction preview custody transfer failed"}});
                      }
                    },
                .progress =
                    [&](std::size_t completed, std::size_t total) {
                      if (progress)
                        progress({++sequence, completed, total, "Processed"});
                    },
                .decoded =
                    [&](std::size_t decoded, std::size_t total) {
                      if (progress)
                        progress({++sequence, decoded, total, "Decoded"});
                    },
                .retirement = retirement,
              });
        } catch (...) {
          const auto failure = std::current_exception();
          media.Finish(false);
          std::rethrow_exception(failure);
        }
        result.cancelled = result.cancelled || stop.stop_requested();
        media.Finish(!result.cancelled);
        if (!result.cancelled && json) {
          json->Complete();
          if (published)
            published(operation.output_path);
        }
        return contracts::make_compute_terminal(
            result.cancelled ? contracts::ComputeOperationOutcome::Cancelled
                             : contracts::ComputeOperationOutcome::Succeeded,
            0U, result.processed_images,
            result.cancelled || !json ? std::string{} : operation.output_path.string());
      },
      {}, false);  // PredictionSession owns the atomic output completion boundary.
}

/// Coordinates prediction execution, source inspection, playback and preview publication.
class PredictSystem::Impl final {
  friend class PredictSystem;

  /// Distinguishes source changes from successive frames of the same video.
  struct SourceIdentity final {
    /// Selects compiled dataset, image or video identity rules.
    contracts::SourceKind kind{};
    /// Names the selected prediction source for content tracking.
    std::string path;

    /// Treats all indices from a video source as one logical image.
    [[nodiscard]] bool video() const noexcept { return kind == contracts::SourceKind::VideoFile; }

    /// Compares the source kind and path together.
    bool operator==(const SourceIdentity&) const = default;
  };

  /// Tracks accepted pointer input for the active presentation peer.
  WorkspaceInput input_;

public:
  /// Validates visual settings and runtime dependencies before registering preview rendering.
  Impl(SettingsSystem& settings, DatasetSystem& dataset, ModelSystem& model,
       const VisualDeviceSettings visual, PredictRuntimeFactory factory,
       SystemEventSink<event_type> events, DirectComputeResolver resolver)
      : settings_(settings),
        dataset_(dataset),
        model_(model),
        visual_(visual),
        events_(std::move(events)),
        factory_(std::move(factory)),
        resolver_(std::move(resolver)),
        worker_(
            [this, visual, topology = mmltk::common::system::NumaTopology::Capture(),
             execution =
                 std::optional<mmltk::frameworks::gpu::DeviceExecution>{}](auto revisions) mutable {
              if (!execution)
                execution = mmltk::frameworks::gpu::resolve_device_execution(
                    visual.device, topology, visual.numa_node);
              return make_visual_runtime(visual, *execution, std::move(revisions), 2U, {},
                                         frameworks::gpu::DeviceContextMode::Isolated,
                                         PreviewContext(*execution));
            },
            [this](const std::exception_ptr failure) { RenderingFailed(failure); }) {
    if (!visual_.valid())
      throw contracts::UnavailableError("prediction visual device is unavailable");
    if (!factory_ || !resolver_)
      throw contracts::UnavailableError(
          "prediction runtime factory or placement resolver is unavailable");
    worker_.RegisterContinuation([this](auto& runtime, auto stop) { return Render(runtime, stop); },
                                 {}, true);
  }

  /// Shuts down inspection, inference and visualization before releasing their dependencies.
  ~Impl() { Shutdown(); }

  /// Snapshots settings, model evidence and intent, then schedules validation and inference.
  /// Restores the prior snapshot if scheduling throws.
  [[nodiscard]] PredictSnapshot Start(contracts::PredictWorkflowIntent intent) {
    {
      std::scoped_lock lock(mutex_);
      RequireStartAdmissionLocked();
    }
    // CLEANUP-IGNORE: Predict begins from canonical settings but then owns a distinct visual operation path.
    auto settings = settings_.capture_workflow();
    auto admission = model_.admission();
    const auto& configured_request = settings.settings.workflows.predict.request;
    const auto configuration =
        resolver_(configured_request.device_id, configured_request.numa_node);
    const auto receiver_execution = resolve_visual_device_execution(visual_);
    PredictSnapshot admitted;
    {
      std::scoped_lock admission_lock(mutex_);
      RequireStartAdmissionLocked();
      const auto prior = state_;
      const auto& source = settings.settings.workflows.predict.source;
      SourceIdentity key{source.kind, {}};
      if (const auto member = contracts::prediction_source_member(key.kind))
        key.path = source.*member;
      const auto generation = contracts::next_compute_operation(
          state_.operation, "prediction operation generation exhausted");
      state_.revision = detail::PredictRevision::Admit(state_.revision);
      contracts::begin_compute(state_.operation, generation,
                               "Preparing selected prediction inputs");
      state_.deployment.reset();
      state_.execution = mmltk::backend::models::rfdetr::derive_execution_facts(configured_request,
                                                                                settings.revision);
      state_.execution.operation_generation = generation;
      state_.paused = false;
      preview_failure_.clear();
      preview_options_ = intent.preview;
      state_.video = key.video();
      playback_.Reset();
      try {
        run_.Start({
          .policy = configuration.worker_policy(),
          .work = [this, settings = std::move(settings.settings), intent,
                   admission = std::move(admission), source_key = std::move(key), generation,
                   configuration, receiver_execution](
                      const std::stop_token stop) mutable -> direct::LocalRun::Notification {
            if (!preview_retirement_->admission_open())
              throw contracts::UnavailableError("prediction receiver custody is unobservable");
            const auto& selection = admission.selection;
            contracts::ArtifactInspection inspection;
            if (!stop.stop_requested() && source_key.kind == contracts::SourceKind::CompiledDataset)
              inspection = dataset_.Inspect({source_key.path, {}, {}}, selection.key.preset,
                                            selection.key.resolution, stop);
            if (stop.stop_requested())
              return [this] {
                Settled(contracts::make_compute_terminal(
                    contracts::ComputeOperationOutcome::Cancelled));
              };
            settings.workflows.predict.saving = intent.saving;
            auto request = subsystems::system::ComputeIntentMaterializer::Predict(
                settings, inspection, selection);
            if (!request)
              throw contracts::InvalidIntentError(request.error().detail);
            if (stop.stop_requested())
              return [this] {
                Settled(contracts::make_compute_terminal(
                    contracts::ComputeOperationOutcome::Cancelled));
              };
            if (request->source_kind ==
                    mmltk::backend::models::rfdetr::PredictSourceKind::ImageFiles &&
                !std::filesystem::is_regular_file(request->image_inputs.front().image_path))
              throw contracts::InvalidIntentError(
                  "prediction image is not a readable regular file");
            if (request->source_kind ==
                    mmltk::backend::models::rfdetr::PredictSourceKind::VideoFile &&
                !std::filesystem::is_regular_file(request->video_path))
              throw contracts::InvalidIntentError(
                  "prediction video is not a readable regular file");
            PredictionRunOutput media_output;
            media_output.saving = intent.saving;
            media_output.preview = intent.preview;
            if (request->source_kind ==
                mmltk::backend::models::rfdetr::PredictSourceKind::CompiledDataset) {
              if (inspection.splits.empty())
                throw contracts::InvalidIntentError("prediction dataset is empty");
              media_output.population = inspection.splits.front().image_count;
              if (intent.compiled_population &&
                  intent.compiled_population != media_output.population)
                throw contracts::InvalidIntentError(
                    "prediction dataset count changed after inspection");
              if (!intent.compiled_population)
                media_output.saving.compiled_total =
                    std::min(media_output.saving.compiled_total, media_output.population);
              if (intent.saving.compiled_enabled &&
                  intent.saving.compiled_mode == contracts::PredictionCompiledSampling::Total &&
                  media_output.saving.compiled_total > media_output.population)
                throw contracts::InvalidIntentError(
                    "prediction Total exceeds the admitted dataset count");
              if (media_output.saving.compiled_enabled) {
                const auto count = detail::PredictionSelection::RequestedCount(
                    media_output.population, media_output.saving);
                media_output.processing_population = detail::PredictionSelection::Eligible(
                    media_output.population, request->limit_images, count);
              }
            }
            const auto& output = settings.workflows.predict.output;
            const auto directory =
                services::reserve_run_output(output, contracts::FeatureId::Predict);
            media_output.directory = directory;
            media_output.progress = [this](const auto& facts) {
              {
                std::scoped_lock lock(mutex_);
                auto artifacts = std::move(state_.operation.output.artifacts);
                state_.operation.output = facts;
                state_.revision = ProgressRevisionLocked().value_or(state_.revision);
                state_.operation.output.merge_artifacts(artifacts);
              }
              Publish(PredictChanged{snapshot()});
            };
            services::relocate_run_report(directory, request->output_path);
            {
              std::scoped_lock lock(mutex_);
              state_.operation.output.directory = directory.string();
              state_.revision = ProgressRevisionLocked().value_or(state_.revision);
            }
            Publish(PredictChanged{snapshot()});
            if (runtime_ && runtime_configuration_ != configuration)
              RetireRuntime();
            if (!retirement_.owner.admission_open() || !preview_retirement_->admission_open())
              throw contracts::UnavailableError("prediction runtime retirement failed");
            const bool initial_runtime = detail::construct_compute_runtime(
                runtime_, runtime_configuration_, factory_, configuration, construction_failed_,
                "prediction runtime factory returned no runtime");
            try {
              if (initial_runtime)
                static_cast<void>(PreviewContext(receiver_execution));
            } catch (const mmltk::frameworks::gpu::CudaContextFailure& error) {
              if (error.terminal())
                throw;
              Product(std::unexpected{std::string{error.what()}}, source_key);
            } catch (const std::exception& error) {
              Product(std::unexpected{std::string{error.what()}}, source_key);
            }
            auto terminal = runtime_->Run(
                std::move(*request), stop, [this](const auto& progress) { Progress(progress); },
                [this, &source_key](std::expected<PredictRuntime::Product, std::string> product) {
                  Product(std::move(product), source_key);
                },
                {.admission = [this, stop] { return playback_.WaitAdmission(stop); },
                 .frame = [this, stop](
                              std::optional<double> timestamp,
                              double fps) { return playback_.Wait(timestamp, fps, stop); }},
                {visual_.maximum_width, visual_.maximum_height},
                [this] {
                  std::unique_lock context_lock(preview_context_mutex_, std::try_to_lock);
                  return context_lock.owns_lock() ? preview_context_ : std::nullopt;
                },
                preview_retirement_, [this](const auto& path) { Artifact(path); }, media_output,
                generation,
                [this, generation](const auto& admitted_execution, const auto& deployment) {
                  {
                    std::scoped_lock lock(mutex_);
                    if (!admit_execution_facts(
                            state_.operation, generation, state_.execution, admitted_execution,
                            "prediction capacity changed during an admitted operation"))
                      return;
                    state_.deployment = deployment;
                    state_.revision = ProgressRevisionLocked().value_or(state_.revision);
                  }
                  Publish(PredictChanged{snapshot()});
                },
                admission.evidence);
            // Native source failures already fail RunAndWrite. Optional receiver
            // failure seals custody without changing a completed semantic result.
            if (runtime_->HasUnsafeCustody())
              RetireRuntime();
            if (!terminal.valid_worker_terminal())
              throw std::runtime_error("prediction runtime returned an invalid terminal");
            return [this, terminal = std::move(terminal)]() mutable {
              Settled(std::move(terminal));
            };
          },
          .failure = [this](std::exception_ptr failure) -> direct::LocalRun::Notification {
            RetireRuntime();
            return [this, failure] {
              Failed(failure);
            };
          },
        });
      } catch (...) {
        state_ = prior;
        throw;
      }
      admitted = state_;
    }
    return admitted;
  }

  /// Requests cancellation once per active operation and preserves its generation.
  [[nodiscard]] PredictSnapshot Stop() noexcept {
    return run_.Cancel(
        mutex_,
        [this](bool) {
          if (!state_.operation.active)
            return false;
          if (state_.operation.terminal.outcome !=
              contracts::ComputeOperationOutcome::CancellationRequested) {
            const auto revision = detail::PredictRevision::Cancel(state_.revision);
            // Admission and progress preserve this identity while Running.
            if (!revision)
              return false;
            state_.revision = *revision;
            contracts::cancel_compute(state_.operation);
          }
          return true;
        },
        [this] { return state_; },
        [](const PredictSnapshot& snapshot) { return snapshot.operation.generation_frontier; });
  }

  /// Joins inspection and prediction, stops rendering and retires pending products and runtime
  /// resources.
  void Shutdown() noexcept {
    inspection_run_.StopAndJoin();
    run_.StopAndJoin();
    worker_.StopAndWait();
    pending_product_.reset();
    RetireRuntime();
    worker_.FinishStoppedRetirement();
  }

  /// Copies current prediction and preview facts under the controller lock.
  [[nodiscard]] PredictSnapshot snapshot() const {
    std::scoped_lock lock(mutex_);
    return state_;
  }

private:
  /// Rejects competing operations or unresolved GPU custody while state is locked.
  void RequireStartAdmissionLocked() const {
    if (state_.operation.active || state_.inspection.active)
      throw contracts::BusyError("prediction is busy");
    if (construction_failed_ || !retirement_.owner.admission_open() ||
        !preview_retirement_->admission_open())
      throw contracts::UnavailableError("prediction has unobservable CUDA custody");
  }

  /// Creates or reuses the isolated visual receiver while retirement admission remains open.
  mmltk::frameworks::gpu::DeviceContext PreviewContext(
      const mmltk::frameworks::gpu::DeviceExecution& execution) {
    std::scoped_lock lock(preview_context_mutex_);
    if (!preview_retirement_->admission_open())
      throw std::runtime_error("prediction preview retirement admission is closed");
    if (!preview_context_) {
      preview_context_ = detail::CreatePredictionPreviewContext(execution, preview_retirement_);
    }
    return *preview_context_;
  }

  /// Closes a safe runtime or retains it if prediction or preview work remains unsafe.
  void RetireRuntime() noexcept {
    if (!runtime_)
      return;
    if (!runtime_->HasUnsafeCustody() && preview_retirement_->admission_open())
      runtime_->Close();
    if (runtime_->HasUnsafeCustody() || !preview_retirement_->admission_open()) {
      std::move(retirement_.lease)
          .Install(mmltk::frameworks::gpu::TerminalCudaCustody::Share(std::move(runtime_)),
                   cudaErrorUnknown);
    } else
      runtime_.reset();
  }

  /// Serializes receiver context creation and invalidation after drawing failure.
  std::mutex preview_context_mutex_;
  /// Shares one isolated context between inference preview capture and visual rendering.
  std::optional<mmltk::frameworks::gpu::DeviceContext> preview_context_;

  /// Pairs a queued preview or diagnostic with its logical source identity.
  struct PendingProduct final {
    /// Holds the raw prediction result or the reason preview capture failed.
    std::expected<PredictRuntime::Product, std::string> product;
    /// Keeps the pending image associated with the correct logical source.
    std::uint64_t content_identity = 0U;
  };

  /// Replaces pending output, advancing identity for source changes while treating video frames as
  /// continuous.
  void Product(std::expected<PredictRuntime::Product, std::string> product,
               const SourceIdentity& source_key) {
    {
      std::scoped_lock lock(mutex_);
      if (product) {
        const auto image = source_key.video() ? 0 : product->source_index;
        if (source_key_ != source_key || source_image_ != image) {
          if (content_identity_ == std::numeric_limits<std::uint64_t>::max())
            throw contracts::FailedError("prediction content identity exhausted");
          ++content_identity_;
          source_key_ = source_key;
          source_image_ = image;
        }
      }
      pending_product_ = PendingProduct{std::move(product), content_identity_};
    }
    static_cast<void>(worker_.NotifyContinuation());
  }

  /// Draws the latest product into unselected storage, preserving the visible image and its
  /// metadata if an ordinary rendering failure rolls back the candidate.
  detail::VisualRuntimeOwner::Notification Render(
      mmltk::frameworks::gpu::SystemImageRuntime& runtime, std::stop_token stop) {
    if (stop.stop_requested())
      return {};
    try {
      {
        std::scoped_lock lock(mutex_);
        if (!pending_product_)
          return {};
        if (pending_product_->product && pending_product_->product->raw &&
            !pending_product_->product->raw->CompatibleWith(runtime)) {
          pending_product_.reset();
          return [this] {
            PreviewFailed("Prediction preview belongs to a retired visual context");
          };
        }
        if (!pending_product_->product) {
          auto error = std::move(pending_product_->product.error());
          pending_product_.reset();
          return [this, error = std::move(error)]() mutable {
            PreviewFailed(std::move(error));
          };
        }
      }
      // A fallible draw may only acquire unselected replacement storage.
      mmltk::frameworks::gpu::SystemImageRuntime::CompletedOutput baseline;
      auto candidate = worker_.TryAcquireOutput(runtime, baseline);
      if (!candidate.valid())
        return {};
      PendingProduct pending;
      contracts::PredictionRunPreview preview;
      {
        std::scoped_lock lock(mutex_);
        pending = std::move(*pending_product_);
        preview = preview_options_;
        pending_product_.reset();
      }
      if (!pending.product)
        throw std::runtime_error(pending.product.error());
      auto& product = *pending.product;
      if (!product.extent.valid() || !product.raw || product.extent.width > visual_.maximum_width ||
          product.extent.height > visual_.maximum_height)
        throw std::runtime_error("Prediction preview exceeds the visual product limits");
      std::vector<VisualObjectLabel> labels;
      if (preview_class_count_ != product.raw->class_count()) {
        preview_palette_ = mmltk::controller::annotation_class_palette(
            static_cast<std::size_t>(product.raw->class_count()));
        preview_class_count_ = product.raw->class_count();
      }
      const auto& palette = preview_palette_;
      const auto& classes = product.raw->classes();
      labels.reserve(product.raw->predictions().size());
      for (const auto& detection : product.raw->predictions()) {
        const auto category = detection.class_reference;
        labels.push_back(
            {{{detection.bbox_xyxy[0], detection.bbox_xyxy[1]},
              {detection.bbox_xyxy[2], detection.bbox_xyxy[3]}},
             category,
             detection.class_domain,
             detection.score,
             false,
             category >= 0 && static_cast<std::size_t>(category) < palette.size()
                 ? palette[category]
                 : contracts::AnnotationColor{},
             detection.class_domain ==
                         mmltk::backend::data::catalog::ClassReferenceDomain::Foreground &&
                     category >= 0 && static_cast<std::size_t>(category) < classes.size()
                 ? classes[category]
                 : std::string{},
             product.raw->Skeleton(detection)});
        const auto& label = labels.back();
        if (!label.box.valid() || !label.color.valid() || !std::isfinite(label.confidence) ||
            label.name.size() > mmltk::frameworks::reflection::kMaximumNameBytes)
          throw std::runtime_error("Prediction preview metadata exceeds the visual product limits");
      }
      auto document = product.raw->Document(
          contracts::WorkspaceResource::From("predict://image", pending.content_identity),
          static_cast<std::uint32_t>(product.source_index));
      const std::array regions{detail::PredictionPreviewComposition::Region{
        product.raw, {0U, 0U, product.extent.width, product.extent.height}}};
      detail::PredictionPreviewComposition::Draw(
          runtime, candidate, product.extent, regions,
          detail::PredictionPreviewComposition::Options::Prediction(preview));
      auto frame = visual_frame(visual_source::identity, product.extent, candidate.revision());
      frame.content = {0U, 0U, product.extent.width, product.extent.height};
      PredictImageMetadata metadata{pending.content_identity, frame,
                                    document->facts(),        std::move(labels),
                                    product.image_id,         preview};
      if (!visual_metadata_admitted(metadata, kPredictImageByteBudget))
        throw std::runtime_error(
            "Prediction preview metadata exceeds the aggregate publication capacity");
      detail::VisualRuntimeOwner::Notification notification =
          [this, frame, labels = std::move(metadata.labels), identity = product.image_id,
           content_identity = pending.content_identity, preview,
           document = std::move(document)]() mutable {
            std::optional<control::PredictSnapshot> recovered;
            {
              std::scoped_lock lock(mutex_);
              const auto revision = detail::PredictRevision::Frame(
                  state_.revision, state_.operation.active,
                  state_.operation.terminal.outcome ==
                      contracts::ComputeOperationOutcome::CancellationRequested);
              if (!revision)
                return;
              state_.frame = frame;
              document_ = std::move(document);
              state_.document = document_->facts();
              state_.labels = std::move(labels);
              state_.image_id = identity;
              state_.preview = preview;
              state_.content_identity = content_identity;
              state_.revision = *revision;
              if (!preview_failure_.empty()) {
                preview_failure_.clear();
                state_.preview_status_revision = *revision;
                recovered = state_;
              }
            }
            Publish(VisualSourceChanged{});
            if (recovered)
              Publish(PredictChanged{std::move(*recovered)});
          };
      static_cast<void>(runtime.CommitOutput(std::move(candidate)));
      return notification;
    } catch (...) {
      const auto failure = std::current_exception();
      if (!preview_retirement_->admission_open()) {
        static_cast<void>(runtime.Retire(failure));
        throw;
      }
      if (mmltk::frameworks::gpu::is_image_execution_failure(failure) ||
          mmltk::frameworks::gpu::find_image_failure<
              mmltk::backend::ml::runtime::CudaOperationError>(failure))
        throw;
      try {
        std::rethrow_exception(failure);
      } catch (const mmltk::frameworks::gpu::CudaContextFailure& error) {
        if (error.terminal()) {
          static_cast<void>(runtime.Retire(failure));
          throw;
        }
      } catch (...) {
      }
      // PublishRetained settled ordinary partial writes; candidate rollback
      // leaves the selected output valid. Keep its owning runtime alive.
      return [this,
              message = visual_failure_detail(failure, "prediction rendering failed")]() mutable {
        PreviewFailed(std::move(message));
      };
    }
  }

  /// Requests a replaceable revision while preserving identities needed for shutdown.
  [[nodiscard]] std::optional<std::uint64_t> ProgressRevisionLocked() const noexcept {
    return detail::PredictRevision::Progress(
        state_.revision, state_.operation.terminal.outcome ==
                             contracts::ComputeOperationOutcome::CancellationRequested);
  }

  /// Publishes accepted scalar progress without copying retained image metadata.
  void Progress(const contracts::ComputeProgress& progress) noexcept {
    PredictProgressState changed;
    {
      std::scoped_lock lock(mutex_);
      const auto revision = ProgressRevisionLocked();
      if (!revision || !contracts::advance_compute(state_.operation, progress))
        return;
      state_.revision = *revision;
      changed = mmltk::frameworks::reflection::project_record<PredictProgressState>(state_);
    }
    Publish(PredictProgress{std::move(changed)});
  }

  /// Suppresses repeated preview diagnostics and advances preview status on a new failure.
  void PreviewFailed(std::string detail) noexcept {
    PredictSnapshot changed;
    {
      std::scoped_lock lock(mutex_);
      if (preview_failure_ == detail)
        return;
      const auto revision = ProgressRevisionLocked();
      if (!revision)
        return;
      preview_failure_ = detail;
      state_.preview_status_revision = *revision;
      state_.revision = *revision;
      changed = state_;
    }
    Publish(PredictFailed{std::move(changed), std::move(detail)});
  }

  /// Drops a failed GPU receiver when necessary and reports the rendering diagnostic.
  void RenderingFailed(const std::exception_ptr failure) noexcept {
    if (mmltk::frameworks::gpu::is_image_execution_failure(failure)) {
      std::scoped_lock lock(preview_context_mutex_);
      preview_context_.reset();
    }
    PreviewFailed(visual_failure_detail(failure, "prediction rendering failed"));
  }

  /// Records a committed output path within capacity and announces changed state.
  void Artifact(const std::filesystem::path& path) {
    {
      std::scoped_lock lock(mutex_);
      state_.operation.output.append_artifact(path,
                                              "prediction artifact publication capacity exhausted");
      state_.revision = ProgressRevisionLocked().value_or(state_.revision);
    }
    Publish(PredictChanged{snapshot()});
  }

  /// Publishes the terminal outcome and clears the playback pause.
  void Settled(contracts::ComputeTerminal terminal) noexcept {
    PredictSnapshot changed;
    {
      std::scoped_lock lock(mutex_);
      const auto revision = detail::PredictRevision::Complete(state_.revision);
      if (!revision)
        return;
      state_.revision = *revision;
      contracts::complete_compute(state_.operation, std::move(terminal));
      state_.paused = false;
      changed = state_;
    }
    Publish(PredictChanged{std::move(changed)});
  }

  /// Converts an unexpected worker failure into terminal prediction state and a critical
  /// diagnostic.
  void Failed(const std::exception_ptr failure) noexcept {
    auto detail = visual_failure_detail(failure, "prediction worker failed");
    PredictSnapshot failed;
    {
      std::scoped_lock lock(mutex_);
      const auto revision = detail::PredictRevision::Fail(state_.revision);
      if (!revision)
        return;
      state_.revision = *revision;
      contracts::complete_compute(
          state_.operation, contracts::make_compute_terminal(
                                contracts::ComputeOperationOutcome::Failed, 0U, 0U, {}, detail));
      failed = state_;
    }
    Publish(PredictFailed{std::move(failed), std::move(detail)});
  }

  /// Forwards typed visual or prediction events without throwing to the worker.
  template <class Event>
  void Publish(Event event) noexcept {
    publish_visual_event_noexcept(events_, event_type{std::move(event)});
  }

  /// Supplies source, deployment and output directory settings. The start intent supplies saving
  /// and preview choices.
  SettingsSystem& settings_;
  /// Validates compiled input and supplies split populations.
  DatasetSystem& dataset_;
  /// Provides the current model selection and retained file evidence.
  ModelSystem& model_;
  /// Selects the GPU and locality used for visualization.
  VisualDeviceSettings visual_;
  /// Receives operation, failure, progress and committed source notifications.
  SystemEventSink<event_type> events_;
  /// Protects publication state and pending preview handoff.
  mutable std::mutex mutex_;
  /// Stores the latest prediction controls and committed image description.
  PredictSnapshot state_;
  /// Retains immutable prediction annotations matching the visible frame.
  std::shared_ptr<const VisualDocument> document_;
  /// Holds the newest product awaiting visual worker consumption.
  std::optional<PendingProduct> pending_product_;
  /// Freezes drawing choices for the admitted prediction run.
  contracts::PredictionRunPreview preview_options_;
  /// Tracks category domain width used to build the preview palette.
  int preview_class_count_ = 0;
  /// Reuses annotation colors for the current prediction classes.
  std::vector<contracts::AnnotationColor> preview_palette_;
  /// Identifies the last successful prediction source delivered for drawing.
  SourceIdentity source_key_;
  /// Remembers the last preview diagnostic to suppress duplicates.
  std::string preview_failure_;
  /// Monotonic identity advancing when the logical source image changes.
  std::uint64_t content_identity_ = 0U;
  /// Tracks the selected image index, using zero across a video's frames.
  std::int64_t source_image_ = 0;
  /// Controls pausing and presentation deadlines for video inference.
  detail::PredictionPlayback playback_;
  /// Constructs a prediction backend for the selected placement.
  PredictRuntimeFactory factory_;
  /// Blocks restart after unsafe CUDA failure during runtime construction.
  std::atomic_bool construction_failed_ = false;
  /// Resolves device and NUMA settings before worker admission.
  DirectComputeResolver resolver_;
  /// Determines whether an existing prediction runtime matches the requested placement.
  std::optional<DirectComputeConfiguration> runtime_configuration_;
  /// Provides reserved custody for an unsafe inference runtime.
  mmltk::frameworks::gpu::ReservedCudaRetirement retirement_;
  /// Shares terminal capacity across captured frames, host buffers, contexts and allocation growth.
  /// Each slot requires two claims. Six host buffers, two source claims, four receiver and context
  /// claims and two growth claims complete the budget.
  PredictRuntime::PreviewRetirement preview_retirement_ =
      std::make_shared<mmltk::frameworks::gpu::TerminalCudaRetirementOwner>(
          2U * detail::PredictionPreviewPool::kSlotCapacity + 14U);
  /// Retains the inference backend across compatible operations.
  std::shared_ptr<PredictRuntime> runtime_;
  /// Controls the active inference worker and its stop request.
  direct::LocalRun run_;
  /// Owns asynchronous source inspection separately from inference.
  direct::LocalRun inspection_run_;
  /// Serializes visual drawing, committed frame borrowing and workspace retirement.
  detail::VisualRuntimeOwner worker_;
};

PredictSystem::PredictSystem(SettingsSystem& settings, DatasetSystem& dataset, ModelSystem& model,
                             const VisualDeviceSettings visual, PredictRuntimeFactory factory,
                             SystemEventSink<event_type> events, DirectComputeResolver resolver)
    : impl_(std::make_unique<Impl>(settings, dataset, model, visual, std::move(factory),
                                   std::move(events), std::move(resolver))) {
}

PredictSystem::~PredictSystem() = default;

PredictSnapshot PredictSystem::Inspect(PredictionSourceQuery query) {
  if (query.path.empty())
    throw contracts::InvalidIntentError("prediction dataset path is empty");
  const auto selected = impl_->model_.selection();
  {
    std::scoped_lock lock(impl_->mutex_);
    if (impl_->state_.operation.active || impl_->state_.inspection.active)
      throw contracts::BusyError("prediction dataset inspection is busy");
    impl_->state_.revision = detail::PredictRevision::Admit(impl_->state_.revision);
    impl_->state_.inspection = {query.path, 0U, true, {}};
  }
  try {
    const auto finish = [this,
                         path = query.path](std::expected<std::uint64_t, std::string> result) {
      {
        std::scoped_lock lock(impl_->mutex_);
        auto& facts = impl_->state_.inspection;
        if (facts.path != path)
          return;
        impl_->state_.revision = detail::PredictRevision::Admit(impl_->state_.revision);
        facts.active = false;
        if (result)
          facts.count = *result;
        else
          facts.error = contracts::bounded_artifact_detail(result.error());
      }
      impl_->Publish(PredictChanged{snapshot()});
    };
    impl_->inspection_run_.Start(
        {.work = [this, path = std::move(query.path), selected,
                  finish](std::stop_token stop) -> direct::LocalRun::Notification {
           auto result = impl_->dataset_.Inspect({path, {}, {}}, selected.key.preset,
                                                 selected.key.resolution, stop);
           return [finish, result = std::move(result)] {
             if (result.available() && result.splits.size() == 1U)
               finish(result.splits.front().image_count);
             else
               finish(std::unexpected{result.detail.empty()
                                          ? std::string{"prediction dataset is unavailable"}
                                          : result.detail});
           };
         },
         .failure = [finish](std::exception_ptr error) -> direct::LocalRun::Notification {
           return [finish, error] {
             finish(std::unexpected{
               visual_failure_detail(error, "prediction dataset inspection failed")});
           };
         }});
  } catch (...) {
    std::scoped_lock lock(impl_->mutex_);
    impl_->state_.inspection.active = false;
    throw;
  }
  return snapshot();
}

PredictSnapshot PredictSystem::Start(contracts::PredictWorkflowIntent intent) {
  return impl_->Start(intent);
}

PredictSnapshot PredictSystem::Pause(PredictPauseIntent intent) {
  {
    std::scoped_lock lock(impl_->mutex_);
    if (!impl_->state_.operation.active || !impl_->state_.video)
      return impl_->state_;
    const auto revision = detail::PredictRevision::Progress(impl_->state_.revision, false);
    if (!revision)
      return impl_->state_;
    impl_->state_.revision = *revision;
    impl_->state_.paused = intent.paused;
  }
  impl_->playback_.Pause(intent.paused);
  const auto changed = impl_->snapshot();
  impl_->Publish(PredictChanged{changed});
  return changed;
}

PredictSnapshot PredictSystem::Stop(contracts::PredictWorkflowIntent) noexcept {
  return impl_->Stop();
}

// CLEANUP-IGNORE: Predict exposes ordinary sealed lifecycle/read methods; VisualRuntimeOwner already owns shared workspace behavior.
void PredictSystem::Shutdown() noexcept {
  impl_->Shutdown();
}

PredictSnapshot PredictSystem::snapshot() const {
  return impl_->snapshot();
}

VisualSourceObservation PredictSystem::ObserveSource() const {
  return visual_source::Observe(impl_->mutex_, impl_->state_);
}

std::optional<PredictImageMetadata> PredictSystem::ImageSnapshot(const VisualFrame& frame) const {
  return visual_source::ImageSnapshot(impl_->mutex_, impl_->state_, frame);
}

VisualDocumentRead PredictSystem::BorrowDocument(const VisualFrame& frame) const {
  std::shared_ptr<const VisualDocument> document;
  PredictImageMetadata image;
  {
    std::scoped_lock lock(impl_->mutex_);
    if (impl_->state_.frame != frame || !impl_->document_)
      return {};
    document = impl_->document_;
    image = visual_source::ImageOf(impl_->state_);
  }
  auto read = borrow_visual_document(image, std::move(document),
                                     [this] { return impl_->worker_.Borrow(); });
  if (!read.pixels.valid())
    return {};
  return read;
}

mmltk::frameworks::gpu::BorrowedImageProductReadView PredictSystem::BorrowFrame() const {
  return borrow_matching_visual_product(impl_->mutex_, impl_->state_.frame, impl_->worker_);
}

detail::VisualRuntimeOwner& PredictSystem::WorkspaceOwner() const noexcept {
  return impl_->worker_;
}
template class VisualWorkspaceProducer<PredictSystem>;
}  // namespace mmltk::controller

namespace mmltk::controller {
void PredictSystem::Input(WorkspaceMouse mouse) {
  std::scoped_lock lock(impl_->mutex_);
  impl_->input_.Accept(std::move(mouse), visual_source::kind,
                       impl_->worker_.stopped() ? "Predict input is unavailable" : nullptr);
}

void PredictSystem::SetInputPeer(std::uint64_t epoch) {
  std::scoped_lock lock(impl_->mutex_);
  impl_->input_.SetPeer(epoch);
}
}  // namespace mmltk::controller
