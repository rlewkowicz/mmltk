#include "src/controller/subsystems/system/compute_intent_materializer.h"
#include "src/controller/presentation/workspace_input.h"
#include "src/controller/subsystems/live/live_system.h"
#include "src/controller/subsystems/live/live_analysis_configuration.h"
#include "src/controller/services/settings/settings_system.h"
#include "src/controller/contracts/settings.h"
#include "src/controller/subsystems/system/model_system.h"
#include "src/controller/subsystems/system/dataset_system.h"
#include "src/backend/data/compiled/compiled_format_limits.h"
#include "src/controller/subsystems/export/export_system.h"
#include "src/controller/contracts/model_selection.h"
#include "src/controller/presentation/annotation_palette.h"
#include "src/frameworks/serialization/reflected_cbor.h"
#include <cmath>
#include <spdlog/spdlog.h>
#include "src/controller/presentation/visual_runtime_owner.h"
#include "src/frameworks/gpu/image/image_failure.h"
#include "src/frameworks/gpu/runtime/system_image_runtime.h"
#include <condition_variable>
#include <thread>
#include <algorithm>
#include <iterator>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <utility>
#include <vector>
#include "src/controller/contracts/compute.h"
import mmltk.common.logging.mmltk_logging;
namespace mmltk::controller {
namespace {
std::optional<LiveImageMetadata> project_live_metadata(const VisualFrame& frame, const mmltk::backend::media::live::LiveAnalysisProduct& analysis) {
 LiveImageMetadata metadata{.frame = frame, .analyzed = analysis.analyzed()};
 for (const auto& region : analysis.regions()) {
  const auto palette = annotation_class_palette(region.class_catalog ? region.class_catalog->size() : 0U);
  for (std::size_t index = 0; index < region.count; ++index) {
   const auto category = region.class_references[index];
   const auto& box = region.boxes_xyxy[index];
   VisualObjectLabel label{.box = {{box[0], box[1]}, {box[2], box[3]}}, .class_reference = category, .class_domain = region.class_domain, .confidence = region.confidences[index]};
   if (region.class_domain == mmltk::backend::data::catalog::ClassReferenceDomain::Foreground && region.class_catalog && category >= 0 &&
       static_cast<std::size_t>(category) < region.class_catalog->size()) {
    label.name = region.class_catalog->names()[category];
    label.color = palette[category];
    if (region.keypoints_available) {
     label.skeleton.schema = region.class_catalog->keypoints(category);
     const auto count = region.keypoint_counts[index];
     if (count < 0 || static_cast<std::size_t>(count) != label.skeleton.schema.names.size()) throw contracts::InvalidIntentError("Live joint meaning differs from its class schema");
     for (int joint = 0; joint < count; ++joint) {
      const auto& point = region.keypoints[index * region.keypoint_capacity + joint];
      VisualKeypoint value{.point = {point.x, point.y}, .confidence = point.confidence};
      value.Sanitize();
      if (std::isfinite(point.covariance_xx) && std::isfinite(point.covariance_xy) && std::isfinite(point.covariance_yy))
       value.covariance = std::array{point.covariance_xx, point.covariance_xy, point.covariance_yy};
      label.skeleton.joints.push_back(value);
     }
    }
   }
   if (metadata.labels.size() == contracts::kAnnotationObjectCapacity) return std::nullopt;
   metadata.labels.push_back(std::move(label));
  }
 }
 return metadata;
}
std::shared_ptr<const VisualDocument> live_document(const VisualFrame& frame, std::shared_ptr<const mmltk::backend::media::live::LiveAnalysisProduct> product, const LiveImageMetadata& metadata) {
 auto document = std::make_shared<VisualDocument>();
 document->BindResource(contracts::WorkspaceResource::From("live://frame", frame.revision));
 std::shared_ptr<const mmltk::backend::data::catalog::ClassCatalog> catalog;
 struct Mask final {
  backend::ml::runtime::AnalysisRegion region;
  backend::media::live::LiveRetainedMasks plane;
  std::size_t instance;
 };
 auto masks = std::make_shared<std::vector<Mask>>();
 std::size_t label_index = 0;
 for (const auto& region : product->regions()) {
  if (region.class_catalog) {
   if (catalog && !catalog->ordered_equal(*region.class_catalog)) throw contracts::InvalidIntentError("Live regions disagree on class meaning");
   if (!catalog) {
    catalog = region.class_catalog;
    document->SetCatalog(*catalog);
   }
  }
  for (std::size_t index = 0; index < region.count; ++index, ++label_index) {
   const auto& label = metadata.labels.at(label_index);
   if (!catalog || label.class_domain != mmltk::backend::data::catalog::ClassReferenceDomain::Foreground) continue;
   contracts::AnnotationObject object{.name = contracts::AnnotationText::From("object " + std::to_string(document->scene.objects.size() + 1U)), .box = label.box};
   object.category = static_cast<std::uint16_t>(label.class_reference);
   object.mask.present = region.masks_available;
   const auto joints = label.skeleton.Annotations();
   const auto& area = region.source_region;
   document->AppendSourceObject(std::move(object),
    {static_cast<float>(area.x) / static_cast<float>(frame.extent.width), static_cast<float>(area.y) / static_cast<float>(frame.extent.height),
     static_cast<float>(area.x + area.width) / static_cast<float>(frame.extent.width), static_cast<float>(area.y + area.height) / static_cast<float>(frame.extent.height)},
    joints);
   masks->push_back({area, region.masks, index});
  }
 }
 if (!catalog) document->scene.categories.push_back({.value = "object"});
 document->scene.palette = annotation_class_palette(document->scene.categories.size());
 document->read_mask = [masks, extent = frame.extent](std::size_t index, VisualDocument::MaskScratch& scratch) -> VisualDocument::MaskSampler {
  if (index >= masks->size()) return {};
  const auto& mask = (*masks)[index];
  auto pixels = mask.plane.Read(mask.instance, scratch);
  if (!pixels.data) return {};
  return [pixels, area = mask.region, extent](float x, float y) {
   const auto px = std::floor(x * float(extent.width)) - float(area.x), py = std::floor(y * float(extent.height)) - float(area.y);
   return px >= 0 && py >= 0 && px < float(area.width) && py < float(area.height) && pixels.contains(static_cast<unsigned>(px), static_cast<unsigned>(py), area.width, area.height);
  };
 };
 return document;
}
std::string describe_capture_status(const backend::media::capture::Status& status) {
 if (status.ok()) return {};
 return status.message + " (status " + std::to_string(std::to_underlying(status.code)) + ")";
}
std::string describe_capture_stop(const LiveStopResult& stopped) {
 auto detail = describe_capture_status(stopped.operation);
 const auto retirement = describe_capture_status(stopped.retirement);
 if (!retirement.empty() && detail != retirement) {
  if (!detail.empty()) detail += "; ";
  detail += retirement;
 }
 return detail;
}
}  // namespace
void LiveAlgorithm::Start(const LiveCaptureStart& request, std::shared_ptr<const LiveAnalysisConfiguration> analysis, std::stop_token stop) {
 if (capture_open_ || !stopped_.retirement.ok()) throw std::logic_error("Live capture has outstanding custody");
 stopped_ = {};
 stopped_by_retirement_ = false;
 capture_open_ = true;
 OpenCapture(request, std::move(analysis), stop);
}
const LiveStopResult& LiveAlgorithm::Stop() noexcept {
 if (std::exchange(capture_open_, false)) stopped_ = CloseCapture();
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
 if (!stopped_.retirement.ok() || (stopped_by_retirement_ && !stopped_.operation.ok())) {
  released.all_released = released.all_released && stopped_.retirement.ok();
  try {
   throw std::runtime_error(describe_capture_stop(stopped_));
  } catch (...) { released.failure = frameworks::gpu::combine_image_failures(released.failure, std::current_exception()); }
 }
 return released;
}
LiveAnalysisRead::LiveAnalysisRead(
 VisualFrame frame, mmltk::frameworks::gpu::BorrowedImageProductReadView image, std::shared_ptr<const mmltk::backend::media::live::LiveAnalysisProduct> analysis) noexcept
    : frame_(frame), analysis_(std::move(analysis)), image_(std::move(image)) {}
class LiveSystem::Impl final {
 WorkspaceInput input_;

public:
 Impl(const VisualDeviceSettings settings, LiveRuntimeFactory factory, SystemEventSink<event_type> events, VisualDiagnosticSink diagnostics, SettingsSystem* application_settings, ModelSystem* model,
  LiveNativeConfiguration configuration, DatasetSystem* dataset)
     : settings_(settings),
       application_settings_(application_settings),
       model_(model),
       dataset_(dataset),
       events_(std::move(events)),
       diagnostics_(diagnostics),
       configuration_(std::move(configuration)),
       admitted_device_(settings.device),
       worker_(settings.device,
        [this, factory = std::move(factory)](int ordinal, auto revisions) {
         auto device = settings_;
         device.device = ordinal;
         if (ordinal != settings_.device) device.numa_node = -1;
         return factory(device, configuration_, std::move(revisions));
        }, [this](const std::exception_ptr failure) { Settle(failure, !worker_.HasRuntime()); }),
       discovery_([this](std::stop_token stop) { Discover(stop); }) {
  if (!settings_.valid()) throw contracts::InvalidIntentError("Live device settings are invalid");
  worker_.RegisterContinuation([this](auto& runtime, const std::stop_token stop) { return Capture(runtime, stop); }, {}, true);
 }
 ~Impl() { Shutdown(); }
 LiveVideoDevicesChanged RefreshVideoDevices() {
  std::scoped_lock lock(mutex_);
  if (shutting_down_) throw contracts::UnavailableError("Live device discovery is stopped");
  if (!devices_.refreshing && !state_.running) {
   ++devices_.revision;
   devices_.refreshing = true;
   discovery_ready_.notify_one();
  }
  return devices_;
 }
 void Discover(std::stop_token stop) {
  std::unique_lock lock(mutex_);
  while (discovery_ready_.wait(lock, stop, [this] { return devices_.refreshing; }) && !stop.stop_requested()) {
   lock.unlock();
   backend::media::capture::VideoDeviceInventory inventory;
   try {
    const auto selected = application_settings_ ? application_settings_->snapshot().settings_state.workflows.live.video_device_path : std::string{};
    inventory = backend::media::capture::discover_video_devices(configuration_.video_device_directory, configuration_.capture_api, stop, selected);
   } catch (const std::exception& error) { inventory.error = std::string_view{error.what()}.substr(0, frameworks::reflection::kMaximumNameBytes); }
   lock.lock();
   if (stop.stop_requested()) return;
   devices_.inventory = std::move(inventory);
   devices_.refreshing = false;
   ++devices_.revision;
   auto result = devices_;
   lock.unlock();
   Publish(std::move(result));
   lock.lock();
  }
 }
 LiveSnapshot Start(LiveStart request) {
  if (!request.rate_cap.denominator) throw contracts::InvalidIntentError("Live frame-rate denominator must be positive");
  if (request.source == LiveSource::VideoDevice) {
   if (request.extent == VisualExtent{}) request.extent = {configuration_.capture_width, configuration_.capture_height};
   if (!request.extent.valid()) throw contracts::InvalidIntentError("Live camera width and height must both be positive");
   if (request.extent.width > settings_.maximum_width || request.extent.height > settings_.maximum_height)
    throw contracts::InvalidIntentError("Live camera size " + std::to_string(request.extent.width) + "x" + std::to_string(request.extent.height) + " exceeds capture capacity " +
                                        std::to_string(settings_.maximum_width) + "x" + std::to_string(settings_.maximum_height));
  }
  request.rate_cap = request.rate_cap.normalized_cap();
  auto device = settings_.device;
  contracts::LiveViewState live_settings;
  if (application_settings_) {
   application_settings_->require_loaded();
   auto installed = application_settings_->snapshot();
   live_settings = std::move(installed.settings_state.workflows.live);
   device = live_settings.request.device_id;
   if (std::ranges::none_of(installed.cuda_devices, [device](const auto& gpu) { return gpu.ordinal == device; }))
    throw contracts::UnavailableError("Live CUDA GPU " + std::to_string(device) + " is unavailable");
  }
  LiveCaptureStart capture{request, std::move(live_settings.video_device_path), live_settings.capture_crop};
  const auto initial_capture = LiveCaptureFacts::initial(request.source);
  std::scoped_lock state_lock(mutex_);
  if (shutting_down_) throw contracts::UnavailableError("Live is shutting down");
  if (state_.running) throw contracts::BusyError("Live is already running");
  const auto admitted_revision = contracts::next_compute_generation(state_.revision);
  if (!admitted_revision) throw contracts::FailedError("Live observation revision exhausted");
  std::stop_source next_stop;
  if (!worker_.SubmitDiscrete(
       [this, request = std::move(capture), stop = next_stop.get_token()](mmltk::frameworks::gpu::SystemImageRuntime& runtime, const std::stop_token) -> detail::VisualRuntimeOwner::Notification {
   auto* const algorithm = dynamic_cast<LiveAlgorithm*>(runtime.model());
   if (algorithm == nullptr) throw std::runtime_error("Live capture data plane is unavailable");
   algorithm->SetOutputAvailableSink([this] { static_cast<void>(worker_.NotifyContinuation()); });
   if (stop.stop_requested()) return [this] { Settle(); };
   try {
    algorithm->Start(request, {}, stop);
   } catch (...) {
    const auto failure = std::current_exception();
    const auto& stopped = algorithm->Stop();
    if (!stopped.retirement.ok()) throw std::runtime_error(visual_failure_detail(failure, "Live startup failed") + "; " + describe_capture_status(stopped.retirement));
    return [this, failure] { Settle(failure); };
   }
   if (stop.stop_requested()) return FinishCapture(runtime, *algorithm, FinishReason::Stop);
   bool migrated_frame = false;
   if (selected_output_.valid() && !runtime.Completed().valid()) {
    // Preserve the stopped image in the new pool so it can still be displayed
    // or restored by the crop editor before the next processed frame arrives.
    static_cast<void>(runtime.CopyFrom(selected_output_.Borrow()));
    auto migrated = runtime.Completed();
    auto metadata = preview_metadata_.value_or(committed_metadata_);
    metadata.frame.revision = migrated.revision();
    std::shared_ptr<VisualDocument> document;
    if (!preview_metadata_ && committed_document_) {
     document = std::make_shared<VisualDocument>(*committed_document_);
     document->BindResource(contracts::WorkspaceResource::From("live://frame", metadata.frame.revision));
     metadata.document = document->facts();
    }
    if (!ClaimStartup()) return FinishCapture(runtime, *algorithm, FinishReason::Stop);
    std::scoped_lock lock(mutex_);
    selected_output_ = std::move(migrated);
    state_.frame = metadata.frame;
    state_.document = metadata.document;
    if (preview_metadata_)
     preview_metadata_ = std::move(metadata);
    else {
     committed_metadata_ = std::move(metadata);
     committed_document_ = std::move(document);
    }
    AdvanceRevision();
    migrated_frame = true;
   } else if (!ClaimStartup()) {
    return FinishCapture(runtime, *algorithm, FinishReason::Stop);
   }
   rate_cap_ = request.rate_cap;
   static_cast<void>(worker_.NotifyContinuation());
   if (migrated_frame) return [this] { Publish(LiveChanged{snapshot()}); };
   return {};
  }, [this] { Settle(); }, false, device)) {
   throw contracts::BusyError("Live is already running");
  }
  admitted_device_ = device;
  state_.running = true;
  capture_started_ = false;
  settings_changed_ = true;
  state_.capture = initial_capture;
  state_.performance = {};
  ClearModel();
  state_.crop_pending = false;
  edit_.reset();
  run_stop_ = std::move(next_stop);
  state_.cancellation_requested = false;
  state_.revision = *admitted_revision;
  return state_;
 }
 bool ClaimStartup() noexcept {
  std::scoped_lock lock(mutex_);
  if (state_.cancellation_requested || !worker_.TryCompleteActiveWork()) return false;
  capture_started_ = true;
  return true;
 }
 LiveSnapshot Edit(LiveCropCommand command) {
  std::scoped_lock lock(mutex_);
  if (!state_.running || state_.cancellation_requested) throw contracts::UnavailableError("Live capture is unavailable");
  const bool cancel = std::holds_alternative<backend::media::live::CancelLiveCrop>(command);
  if (!cancel && state_.crop_pending) throw contracts::BusyError("Live crop change is pending");
  if (auto status = state_.capture.check(command); !status.ok()) {
   if (status.code == backend::media::capture::StatusCode::kInvalidArgument) throw contracts::InvalidIntentError(status.message);
   throw contracts::UnavailableError(status.message);
  }
  QueueEdit(std::move(command));
  return state_;
 }
 void QueueEdit(LiveCropCommand command) {
  std::stop_source next;
  static_cast<void>(edit_stop_.request_stop());
  edit_stop_ = std::move(next);
  edit_ = std::move(command);
  state_.crop_pending = true;
  AdvanceRevision();
  static_cast<void>(worker_.NotifyContinuation());
 }
 LiveSnapshot Stop() noexcept {
  bool request_stop = false;
  std::stop_source stop{std::nostopstate};
  LiveSnapshot result;
  {
   std::scoped_lock lock(mutex_);
   if (state_.running && !state_.cancellation_requested) {
    state_.cancellation_requested = true;
    ClearModel();
    if (const auto next = contracts::next_compute_generation(state_.revision)) state_.revision = *next;
    request_stop = true;
    stop = run_stop_;
   }
   result = state_;
  }
  if (request_stop) {
   static_cast<void>(stop.request_stop());
   if (!worker_.RequestActiveStop()) static_cast<void>(worker_.NotifyContinuation());
  }
  return result;
 }
 void Shutdown() noexcept {
  {
   std::scoped_lock lock(mutex_);
   shutting_down_ = true;
  }
  if (discovery_.joinable()) discovery_.request_stop();
  static_cast<void>(Stop());
  if (discovery_.joinable()) discovery_.join();
  {
   std::unique_lock lock(mutex_);
   settled_.wait(lock, [this] { return !state_.running; });
  }
  worker_.StopAndWait();
  selected_output_ = {};
  retained_crop_ = {};
  worker_.FinishStoppedRetirement();
 }
 bool settings_changed_{};
 std::shared_ptr<const LiveAnalysisConfiguration> installed_;
 bool stopped() const noexcept { return worker_.stopped(); }
 LiveSnapshot snapshot() const {
  std::scoped_lock lock(mutex_);
  return state_;
 }
 void Publish(event_type event) noexcept { publish_visual_event_noexcept(events_, std::move(event)); }
 void PublishFrame() noexcept { Publish(event_type{LiveFrameCompleted{snapshot()}}); }
 void Settle(std::exception_ptr failure = {}, bool retired = false) noexcept {
  if (retired) {
   retained_crop_ = {};
   selected_output_ = {};
   failure = frameworks::gpu::combine_image_failures(failure, worker_.FinishDeferredRetirement());
  }
  LiveSnapshot settled;
  int device;
  {
   std::scoped_lock lock(mutex_);
   if (!state_.running && !(retired && state_.frame.valid())) return;
   device = admitted_device_;
   state_.running = false;
   capture_started_ = false;
   if (failure) state_.capture.mode = LiveCaptureMode::Failed;
   if (retired) {
    state_.frame = {};
    state_.document = {};
   }
   installed_.reset();
   ClearModel();
   state_.crop_pending = false;
   edit_.reset();
   state_.cancellation_requested = false;
   if (const auto next = contracts::next_compute_generation(state_.revision)) state_.revision = *next;
   settled = state_;
  }
  settled_.notify_all();
  if (failure) {
   auto detail = visual_failure_detail(failure, "Live operation failed");
   common::logging::report_fatal("Live capture", detail);
   report_visual_worker_failure(diagnostics_, contracts::DiagnosticOwner::Live, device, detail);
   Publish(event_type{LiveFailed{std::move(settled), std::move(detail)}});
  } else
   Publish(event_type{LiveChanged{std::move(settled)}});
 }
 void SettingsChanged() noexcept {
  std::scoped_lock lock(mutex_);
  if (!state_.running) return;
  settings_changed_ = true;
  static_cast<void>(worker_.NotifyContinuation());
 }
 void ApplySettings(LiveAlgorithm& algorithm, int device) {
  if (!application_settings_) return;
  {
   std::scoped_lock lock(mutex_);
   if (!std::exchange(settings_changed_, false)) return;
  }
  auto settings = application_settings_->snapshot().settings_state;
  settings.workflows.live.request.device_id = device;
  const auto& live = settings.workflows.live;
  if (const auto cap = live.rate_cap.normalized_cap(); rate_cap_ != cap) {
   algorithm.SetRateCap(cap);
   rate_cap_ = cap;
  }
  const auto selected = contracts::model_settings_projection(settings, contracts::FeatureId::Live).value_or(contracts::ModelSettingsProjection{});
  const auto phase = algorithm.ModelState().phase;
  const bool same =
   installed_ && (live.enable_model || phase == LiveModelPhase::Ready || phase == LiveModelPhase::Disabled) && selected == installed_->model.selection && live.engine == installed_->model.engine;
  if (!same && (installed_ || live.enable_model)) {
   std::shared_ptr<LiveAnalysisConfiguration> next;
   if (live.enable_model) {
    next = std::make_shared<LiveAnalysisConfiguration>();
    next->model = {selected, live.engine};
    next->prepare = [this, device, weak = std::weak_ptr<const LiveAnalysisConfiguration>{next}](backend::ml::runtime::BorrowedCommandStream stream, std::stop_token stop) {
     const auto current = weak.lock();
     if (!current) throw std::runtime_error("Live model configuration expired");
     const auto& request = current->model;
     if (!model_) throw std::runtime_error("Live model acquisition is unavailable");
     const auto current_preparation = [&] { return !stop.stop_requested() && state_.running && !state_.cancellation_requested && current == installed_; };
     const auto progress = [&](const contracts::ModelProgress& value) {
      if (!value.valid()) throw std::runtime_error("Invalid model preparation progress");
      {
       std::scoped_lock lock(mutex_);
       if (!current_preparation()) return;
       preparation_progress_ = value;
      }
      static_cast<void>(worker_.NotifyContinuation());
     };
     auto acquired = model_->Acquire(request.selection, device, stop, progress);
     AdmittedModelArtifact input{subsystems::system::ComputeIntentMaterializer::ModelArtifact(request.selection.key, acquired.artifact), std::move(acquired.proof)};
     auto prepared = ExportSystem::Prepare(std::move(input), request.engine, device, stream, stop, [&](const contracts::ComputeProgress& value) {
      progress({.stage = contracts::ModelProgressStage::PreparingEngine, .activity = value.status, .completed = value.completed, .total = value.total, .total_known = value.total != 0});
     });
     {
      std::lock_guard lock(mutex_);
      if (current_preparation()) prepared_task_ = acquired.task;
     }
     return prepared;
    };
   }
   {
    std::lock_guard lock(mutex_);
    installed_ = next;
    prepared_task_.reset();
    preparation_progress_ = {};
   }
   algorithm.ReplaceModel(std::move(next));
  }
  algorithm.ConfigureModel(live.enable_model, live.display);
 }
 void AdvanceRevision() {
  const auto next = contracts::next_compute_generation(state_.revision);
  if (!next) throw std::overflow_error("Live observation revision exhausted");
  state_.revision = *next;
 }

private:
 friend class LiveSystem;
 void ClearModel() {
  state_.model_phase = LiveModelPhase::Disabled;
  state_.admitted_model.reset();
  state_.model_progress = {};
  prepared_task_.reset();
  preparation_progress_ = {};
  model_error_.clear();
 }
 bool UpdateModel(const LiveModelState& model) {
  const bool ready = model.phase == LiveModelPhase::Ready && installed_ && prepared_task_;
  const auto& admitted = state_.admitted_model;
  const bool admission_changed =
   ready ? !admitted || admitted->generation != model.generation || admitted->task != *prepared_task_ || admitted->has_masks != model.has_masks || admitted->has_keypoints != model.has_keypoints
         : admitted.has_value();
  if (!admission_changed && state_.model_phase == model.phase && model_error_ == model.error && (model.phase != LiveModelPhase::Preparing || state_.model_progress == preparation_progress_))
   return false;
  if (ready) {
   state_.admitted_model = LiveReadyModel{installed_->model, *prepared_task_, model.generation, model.has_masks, model.has_keypoints};
  } else {
   state_.admitted_model.reset();
   if (model.phase == LiveModelPhase::Failed) prepared_task_.reset();
  }
  state_.model_phase = model.phase;
  state_.model_progress = model.phase == LiveModelPhase::Preparing ? preparation_progress_ : contracts::ModelProgress{};
  model_error_ = model.error;
  return true;
 }
 void RestoreCrop(mmltk::frameworks::gpu::SystemImageRuntime& runtime) {
  if (!retained_crop_.valid()) return;
  runtime.SelectOutput(retained_crop_);
  selected_output_ = retained_crop_;
  {
   std::scoped_lock lock(mutex_);
   state_.frame = committed_metadata_.frame;
   state_.document = committed_metadata_.document;
   preview_metadata_.reset();
  }
  retained_crop_ = {};
 }
 enum class FinishReason { Stop, SourceEnded, MetadataRefusal };
 detail::VisualRuntimeOwner::Notification FinishCapture(mmltk::frameworks::gpu::SystemImageRuntime& runtime, LiveAlgorithm& algorithm, FinishReason reason) {
  worker_.SetOutputRetry(false);
  const auto& stopped = algorithm.Stop();
  LiveSource source;
  {
   std::scoped_lock lock(mutex_);
   source = state_.capture.source;
  }
  std::string detail = describe_capture_stop(stopped);
  if (detail.empty() && reason == FinishReason::SourceEnded) detail = "Live capture ended";
  if (!stopped.retirement.ok() || (source == LiveSource::VideoDevice && (!stopped.operation.ok() || reason == FinishReason::SourceEnded))) {
   if (reason == FinishReason::MetadataRefusal) detail = "Live metadata refusal cleanup failed: " + detail;
   if (reason == FinishReason::Stop) detail = "Live stop failed: " + detail;
   throw std::runtime_error(detail);
  }
  RestoreCrop(runtime);
  std::exception_ptr failure;
  if (!stopped.operation.ok() || reason == FinishReason::SourceEnded)
   failure = std::make_exception_ptr(std::runtime_error(detail));
  else if (reason == FinishReason::MetadataRefusal)
   failure = std::make_exception_ptr(contracts::InvalidIntentError("Live image metadata exceeds the aggregate publication capacity"));
  return [this, failure] { Settle(failure); };
 }
 detail::VisualRuntimeOwner::Notification Capture(mmltk::frameworks::gpu::SystemImageRuntime& runtime, const std::stop_token worker_stop) {
  auto* const algorithm = dynamic_cast<LiveAlgorithm*>(runtime.model());
  if (!algorithm) throw std::runtime_error("Live capture data plane is unavailable");
  std::stop_token run_stop;
  std::stop_source stop_source{std::nostopstate};
  {
   std::scoped_lock lock(mutex_);
   if (!state_.running || !capture_started_) return {};
   run_stop = run_stop_.get_token();
   stop_source = run_stop_;
  }
  std::stop_callback stopping(worker_stop, [stop_source]() mutable { static_cast<void>(stop_source.request_stop()); });
  if (run_stop.stop_requested()) return FinishCapture(runtime, *algorithm, FinishReason::Stop);
  ApplySettings(*algorithm, runtime.device());
  std::optional<LiveCropCommand> command;
  std::stop_source editing{std::nostopstate};
  {
   std::scoped_lock lock(mutex_);
   command = std::exchange(edit_, {});
   if (command) editing = edit_stop_;
  }
  backend::media::capture::Status status;
  if (command) {
   std::stop_callback stop_edit(run_stop, [&editing] { static_cast<void>(editing.request_stop()); });
   status = algorithm->Edit(std::move(*command), editing.get_token());
  }
  const auto capture = algorithm->CaptureFacts();
  if (!capture) return FinishCapture(runtime, *algorithm, FinishReason::SourceEnded);
  const auto& facts = *capture;
  if (run_stop.stop_requested()) {
   static_cast<void>(worker_.NotifyContinuation());
   return {};
  }
  const auto model = algorithm->ModelState();
  std::optional<LiveSnapshot> capture_update, model_update;
  bool performance_changed = false;
  {
   std::scoped_lock lock(mutex_);
   if (editing.stop_requested() || state_.cancellation_requested) {
    static_cast<void>(worker_.NotifyContinuation());
    return {};
   }
   const bool capture_changed = state_.capture != facts || command;
   if (capture_changed) {
    state_.capture = facts;
    state_.crop_pending = edit_.has_value();
   }
   performance_changed = state_.performance != model.performance;
   state_.performance = model.performance;
   const bool model_changed = UpdateModel(model);
   // Every published capture observation carries the current analyzer admission.
   // Keep distinct operation/model notifications and their error outcomes.
   if (capture_changed) {
    AdvanceRevision();
    capture_update = state_;
   }
   if (model_changed) {
    AdvanceRevision();
    model_update = state_;
   }
  }
  if (performance_changed)
   common::logging::observe("live", spdlog::level::trace, [&](auto& log) {
    const auto& p = model.performance;
    log.trace(
     R"({{"event":"live.performance.summary","session":{},"capture_ms":{},"source_ms":{},"upload_ms":{},"inference_ms":{},"total_ms":{},"capture_fps":{},"detection_fps":{},"capture_samples":{},"source_samples":{},"upload_samples":{},"inference_samples":{},"total_samples":{},"capture_dropped":{},"ingress_dropped":{},"model_dropped":{}}})",
     facts.identity.session, p.capture_ms, p.source_ms, p.upload_ms, p.inference_ms, p.total_ms, p.capture_fps, p.detection_fps, p.capture_samples, p.source_samples, p.upload_samples,
     p.inference_samples, p.total_samples, p.capture_dropped, p.ingress_dropped, p.model_dropped);
   });
  if (capture_update || model_update) {
   static_cast<void>(worker_.NotifyContinuation());
   return [this, capture_update = std::move(capture_update), model_update = std::move(model_update), status = std::move(status), withdrawn = editing.get_token(), model, device = runtime.device()] {
    if (capture_update && !withdrawn.stop_requested()) {
     if (!status.ok())
      Publish(event_type{LiveFailed{*capture_update, visual_failure_detail({}, status.message)}});
     else
      Publish(event_type{LiveChanged{*capture_update}});
    }
    if (model_update) {
     if (model.phase == LiveModelPhase::Failed) {
      common::logging::report_fatal("Live model", model.error);
      report_visual_worker_failure(diagnostics_, contracts::DiagnosticOwner::Live, device, model.error);
      Publish(event_type{LiveFailed{*model_update, visual_failure_detail({}, model.error)}});
     } else
      Publish(event_type{LiveChanged{*model_update}});
    }
   };
  }
  if (facts.mode != LiveCaptureMode::Processing && !retained_crop_.valid()) {
   std::scoped_lock lock(mutex_);
   if (!preview_metadata_ && committed_metadata_.frame.valid()) retained_crop_ = runtime.Completed();
  }
  const auto performance_update = [&]() -> detail::VisualRuntimeOwner::Notification {
   if (!performance_changed) return {};
   LiveSnapshot snapshot;
   {
    std::scoped_lock lock(mutex_);
    AdvanceRevision();
    snapshot = state_;
   }
   return [this, snapshot = std::move(snapshot)] { Publish(event_type{LiveFrameCompleted{snapshot}}); };
  };
  // Live writes both planes from scratch. Giving the pool the selected image as
  // a writable baseline could replace it in place while every other slot is held.
  mmltk::frameworks::gpu::SystemImageRuntime::CompletedOutput no_baseline;
  auto candidate = worker_.TryAcquireOutput(runtime, no_baseline);
  if (!candidate.valid()) {
   diagnostics_.Emit([&] {
    return VisualDiagnosticFact{
     .system = contracts::DiagnosticOwner::Live,
     .operation = VisualDiagnosticOperation::FrameOutputBusy,
     .device = runtime.device(),
     .generation = runtime.OutputFacts().revision,
     .detail = facts.identity.session
    };
   });
   return performance_update();
  }
  LiveFrameId observed_screen_frame{};
  const auto output = algorithm->AcquireOutput(facts.source == LiveSource::Screen && diagnostics_.valid() ? &observed_screen_frame : nullptr);
  if (!output) return performance_update();
  const auto extent = output->extent;
  if (!extent.valid() || extent.width > settings_.maximum_width || extent.height > settings_.maximum_height) throw std::runtime_error("Live output exceeds receiver capacity");
  // Every retained semantic read holds an image slot. Thus this reusable pool
  // grows only with the image slots actually owned by this runtime and readers,
  // plus the unpublished replacement; it never accumulates per-frame products.
  auto available = std::ranges::find_if(analysis_slots_, [](const auto& slot) { return slot.use_count() == 1; });
  if (available == analysis_slots_.end()) {
   analysis_slots_.push_back(std::make_shared<mmltk::backend::media::live::LiveAnalysisProduct>());
   available = std::prev(analysis_slots_.end());
  }
  auto analysis = *available;
  analysis->Reset();
  bool captured = false;
  std::string render_refusal;
  runtime.PublishRetained(candidate, extent.width, extent.height, [&](const auto target, const auto semantic, const auto stream) {
   captured = algorithm->Capture(target, semantic, stream, *analysis, run_stop);
   if (captured && !output->capture.preview) {
    try {
     algorithm->RenderAnalysis(semantic, stream, *analysis, output->display);
    } catch (const std::length_error& error) { render_refusal = error.what(); } catch (const std::invalid_argument& error) {
     render_refusal = error.what();
    }
   }
  });
  if (!captured || run_stop.stop_requested()) {
   static_cast<void>(worker_.NotifyContinuation());
   return {};
  }
  if (!output->capture.preview && !analysis->ready()) throw std::runtime_error("Live capture did not complete its semantic product");
  auto frame = visual_frame({PresentationSourceKind::Live, 1U}, extent, candidate.revision());
  frame.content = {0U, 0U, extent.width, extent.height};
  const auto refuse = [&](std::string reason) -> detail::VisualRuntimeOwner::Notification {
   if (!output->model_generation) return FinishCapture(runtime, *algorithm, FinishReason::MetadataRefusal);
   algorithm->RejectModel(output->model_generation, std::move(reason));
   static_cast<void>(worker_.NotifyContinuation());
   return {};
  };
  if (!render_refusal.empty()) return refuse(std::move(render_refusal));
  std::optional<LiveImageMetadata> metadata;
  std::shared_ptr<const VisualDocument> document;
  try {
   metadata = output->capture.preview ? std::optional{LiveImageMetadata{.frame = frame}} : project_live_metadata(frame, *analysis);
   if (metadata) {
    metadata->capture = output->capture;
    metadata->model_generation = output->model_generation;
   }
   if (metadata && !output->capture.preview) {
    document = live_document(frame, analysis, *metadata);
    metadata->document = document->facts();
   }
  } catch (const contracts::InvalidIntentError& failure) { return refuse(failure.what()); }
  if (!metadata || !visual_metadata_admitted(*metadata)) return refuse("Live image metadata exceeds the aggregate publication capacity");
  const auto display = output->display;
  if (!display.labels)
   metadata->labels.clear();
  else
   std::erase_if(metadata->labels, [&](const auto& label) { return label.confidence < display.confidence; });
  selected_output_ = runtime.CommitOutput(std::move(candidate));
  {
   std::scoped_lock lock(mutex_);
   if (state_.completed_frames == std::numeric_limits<std::uint64_t>::max()) throw std::overflow_error("Live completed-frame counter exhausted");
   ++state_.completed_frames;
   AdvanceRevision();
   state_.frame = frame;
   state_.document = metadata->document;
   if (output->capture.preview)
    preview_metadata_ = std::move(*metadata);
   else {
    preview_metadata_.reset();
    retained_crop_ = {};
    committed_metadata_ = std::move(*metadata);
    committed_document_ = std::move(document);
    committed_analysis_ = std::move(analysis);
   }
  }
  if (observed_screen_frame.session)
   common::logging::observe("live", spdlog::level::trace, [&](auto& log) {
    log.trace(R"({{"event":"live.screen.published","session":{},"frame":{},"revision":{},"generation":{},"receiver_slots":{},"committed_ns":{}}})", observed_screen_frame.session,
     observed_screen_frame.sequence, frame.revision, output->model_generation, analysis_slots_.size(),
     std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
   });
  diagnostics_.Emit([&] {
   return VisualDiagnosticFact{
    .system = contracts::DiagnosticOwner::Live,
    .operation = VisualDiagnosticOperation::FrameCompleted,
    .device = runtime.device(),
    .generation = runtime.OutputFacts().revision,
    .value = observed_screen_frame.sequence,
    .detail = observed_screen_frame.session
   };
  });
  return [this] { PublishFrame(); };
 }
 // CLEANUP-IGNORE: This system captures its own locked frame before calling the shared borrow_matching_visual_product; runtime borrowing must occur outside that lock.
 [[nodiscard]] mmltk::frameworks::gpu::BorrowedImageProductReadView BorrowFrame() const {
  // CLEANUP-IGNORE: Each system snapshots its own locked frame before using the shared matching-product borrow API outside the lock.
  VisualFrame committed;
  {
   std::scoped_lock lock(mutex_);
   if (!state_.frame.valid()) return {};
   committed = state_.frame;
  }
  return borrow_matching_visual_product(committed, worker_);
 }
 std::vector<std::shared_ptr<mmltk::backend::media::live::LiveAnalysisProduct>> analysis_slots_;
 std::shared_ptr<const mmltk::backend::media::live::LiveAnalysisProduct> committed_analysis_;
 std::shared_ptr<const VisualDocument> committed_document_;
 LiveImageMetadata committed_metadata_;
 VisualDeviceSettings settings_;
 SettingsSystem* application_settings_ = nullptr;
 ModelSystem* model_ = nullptr;
 DatasetSystem* dataset_ = nullptr;
 std::mutex policy_edits_;
 std::optional<LivePolicyCandidate> preview_policy_;
 SystemEventSink<event_type> events_;
 VisualDiagnosticSink diagnostics_{};
 mutable std::mutex mutex_;
 LiveSnapshot state_;
 bool capture_started_ = false;
 std::string model_error_;
 contracts::ModelProgress preparation_progress_;
 std::optional<backend::models::rfdetr::ModelTask> prepared_task_;
 std::condition_variable settled_;
 std::stop_source run_stop_;
 std::uint64_t peer_{};
 std::optional<LiveCropCommand> edit_;
 std::stop_source edit_stop_{std::nostopstate};
 std::optional<LiveImageMetadata> preview_metadata_;
 // Keep the selected image immutable even when a configured pool has one slot.
 mmltk::frameworks::gpu::SystemImageRuntime::CompletedOutput selected_output_, retained_crop_;
 backend::media::capture::SourceRate rate_cap_{};
 LiveNativeConfiguration configuration_;
 int admitted_device_;
 bool shutting_down_{};
 LiveVideoDevicesChanged devices_;
 std::condition_variable_any discovery_ready_;
 detail::VisualRuntimeOwner worker_;
 std::jthread discovery_;
};
LiveSystem::LiveSystem(const VisualDeviceSettings settings, LiveRuntimeFactory factory, SystemEventSink<event_type> events, VisualDiagnosticSink diagnostics, SettingsSystem* application_settings,
 ModelSystem* model, LiveNativeConfiguration configuration, DatasetSystem* dataset)
    : impl_(std::make_unique<Impl>(settings, std::move(factory), std::move(events), diagnostics, application_settings, model, std::move(configuration), dataset)) {}
LiveSystem::~LiveSystem() = default;
LiveVideoDevicesChanged LiveSystem::RefreshVideoDevices() { return impl_->RefreshVideoDevices(); }
void LiveSystem::SettingsChanged() noexcept { impl_->SettingsChanged(); }
LiveSnapshot LiveSystem::Start(const LiveStart request) {
 // CLEANUP-IGNORE: Live facade forwarding preserves its domain-specific Start endpoint.
 return impl_->Start(request);
}
LiveSnapshot LiveSystem::EditPolicy(backend::media::live::LivePolicyEdit edit) {
 namespace live = backend::media::live;
 if (!impl_->application_settings_) throw contracts::UnavailableError("Live policy settings are unavailable");
 LiveSnapshot result;
 {
  std::scoped_lock ordered(impl_->policy_edits_);
  std::uint64_t peer;
  {
   std::scoped_lock lock(impl_->mutex_);
   if (impl_->shutting_down_) throw contracts::UnavailableError("Live is shutting down");
   peer = impl_->peer_;
  }
  std::optional<LivePolicyCandidate> preview;
  if (edit.delivery == live::LiveEditDelivery::Commit) {
   (void)impl_->application_settings_->CommitLivePolicy(edit.version, edit.mutation);
  } else {
   auto installed = impl_->application_settings_->live_policy_candidate();
   if (edit.version != installed.version) throw contracts::BusyError("Live policy edit is stale");
   if (edit.delivery == live::LiveEditDelivery::Preview) {
    if (!contracts::apply_live_policy_edit(installed.policy, edit.mutation)) throw contracts::InvalidIntentError("Live policy preview is invalid");
    preview = std::move(installed);
   } else if (edit.delivery != live::LiveEditDelivery::Cancel) {
    throw contracts::InvalidIntentError("invalid Live policy delivery");
   }
  }
  std::scoped_lock lock(impl_->mutex_);
  if (edit.delivery == live::LiveEditDelivery::Preview && peer != impl_->peer_) throw contracts::BusyError("Live preview peer changed");
  impl_->AdvanceRevision();
  impl_->preview_policy_ = std::move(preview);
  impl_->state_.policy_revision = impl_->state_.revision;
  result = impl_->state_;
 }
 impl_->Publish(LiveChanged{result});
 return result;
}
LivePolicyRead LiveSystem::EffectivePolicy() const {
 if (!impl_->application_settings_) return {};
 // Freeze the preview and its revision while sampling installed Settings.
 // This read only takes the Settings state lock. Persistence and notification
 // run outside that lock, so a writer can finish or notify Live independently.
 std::scoped_lock lock(impl_->mutex_);
 auto installed = impl_->application_settings_->live_policy_candidate();
 const bool preview = impl_->preview_policy_ && impl_->preview_policy_->version == installed.version;
 return {installed.version, impl_->state_.policy_revision, installed.inherited_confidence, preview ? impl_->preview_policy_->policy : std::move(installed.policy)};
}
LiveSaveGeometry LiveSystem::ResolveSaveGeometry(const contracts::LiveSaveSelection& selected) const {
 namespace live = backend::media::live;
 using backend::imaging::resample::ImageResizeMode;
 const auto& preferences = selected.format;
 LiveSaveGeometry result{.source = selected.source, .explicit_bin = selected.explicit_bin, .size = preferences.size};
 const auto fail = [&](std::string_view why) {
  result.phase = LiveSaveGeometryPhase::Failed;
  result.detail = why.substr(0, kVisualFailureByteCapacity);
  return result;
 };
 std::optional<CompiledImageGeometry> bin;
 if (selected.source.available) {
  try {
   if (!impl_->dataset_) throw contracts::UnavailableError("Compiled dataset inspection is unavailable");
   bin = impl_->dataset_->ReadImageGeometry(selected.source.compiled_source);
  } catch (const std::exception& error) {
   if (preferences.size == live::LiveSaveSize::MatchDataset || preferences.resize == live::LiveResizePreference::MatchDataset) return fail(error.what());
   result.detail = std::string_view(error.what()).substr(0, kVisualFailureByteCapacity);
  }
 }
 if (bin) result.bin_extent = bin->extent;
 switch (preferences.resize) {
  case live::LiveResizePreference::MatchDataset: result.resize = bin ? bin->resize : ImageResizeMode::Letterbox; break;
  case live::LiveResizePreference::Letterbox: result.resize = ImageResizeMode::Letterbox; break;
  case live::LiveResizePreference::Stretch: result.resize = ImageResizeMode::Stretch; break;
 }
 switch (preferences.size) {
  case live::LiveSaveSize::MatchDataset:
   if (!bin) return fail("Select an existing compiled dataset or choose Capture or Custom size");
   result.extent = bin->extent;
   break;
  case live::LiveSaveSize::Capture:
   if (!selected.crop.valid()) { result.detail = "Waiting for a committed capture crop"; return result; }
   result.extent = selected.crop;
   break;
  case live::LiveSaveSize::Custom: result.extent = preferences.custom; break;
 }
 if (!result.extent.valid() || result.extent.width > backend::data::MAX_IMAGE_EXTENT || result.extent.height > backend::data::MAX_IMAGE_EXTENT)
  return fail("Save dimensions are outside the compiled dataset range");
 result.phase = LiveSaveGeometryPhase::Ready;
 return result;
}
LiveSnapshot LiveSystem::BeginCropEdit() { return impl_->Edit(backend::media::live::BeginLiveCrop{}); }
LiveSnapshot LiveSystem::ApplyCrop(LiveCrop crop) { return impl_->Edit(crop); }
LiveSnapshot LiveSystem::UndoCrop(backend::media::live::LiveGeometryIdentity identity) { return impl_->Edit(backend::media::live::UndoLiveCrop{identity}); }
LiveSnapshot LiveSystem::CancelCropEdit() { return impl_->Edit(backend::media::live::CancelLiveCrop{}); }
LiveSnapshot LiveSystem::Stop() noexcept {
 // CLEANUP-IGNORE: Live facade forwarding preserves its domain-specific Stop result.
 return impl_->Stop();
}
void LiveSystem::Shutdown() noexcept { impl_->Shutdown(); }
bool LiveSystem::stopped() const noexcept { return impl_->stopped(); }
LiveSnapshot LiveSystem::snapshot() const { return impl_->snapshot(); }
// CLEANUP-IGNORE: Live forwards its sealed source API to its own owner and the existing shared renderer.
std::optional<LiveImageMetadata> LiveSystem::ImageSnapshot(const VisualFrame& frame) const {
 if (!frame.valid() || !borrow_matching_visual_product(frame, impl_->worker_).valid()) return {};
 std::scoped_lock lock(impl_->mutex_);
 if (impl_->state_.frame != frame) return {};
 if (impl_->preview_metadata_ && impl_->preview_metadata_->frame == frame) return impl_->preview_metadata_;
 if (impl_->committed_metadata_.frame == frame) return impl_->committed_metadata_;
 return {};
}
VisualDocumentRead LiveSystem::BorrowDocument(const VisualFrame& frame) const {
 auto read = ReadAnalysis(frame);
 if (!read.valid()) return {};
 std::shared_ptr<const VisualDocument> document;
 std::optional<mmltk::frameworks::serialization::wire::Value> value;
 {
  std::scoped_lock lock(impl_->mutex_);
  if (impl_->committed_metadata_.frame != frame) return {};
  document = impl_->committed_document_;
  auto encoded = mmltk::frameworks::serialization::reflected_transport_value(impl_->committed_metadata_);
  if (!encoded) throw contracts::InvalidIntentError("Live image meaning cannot be encoded");
  value.emplace(std::move(*encoded));
 }
 if (!value || !document) throw contracts::InvalidIntentError("Live image meaning cannot be encoded");
 return {std::move(read.image_), std::move(document), std::make_shared<const mmltk::frameworks::serialization::wire::Value>(std::move(*value))};
}
mmltk::frameworks::gpu::BorrowedImageProductReadView LiveSystem::BorrowFrame() const { return impl_->BorrowFrame(); }
LiveAnalysisRead LiveSystem::ReadAnalysis(const VisualFrame& frame) const {
 std::shared_ptr<const mmltk::backend::media::live::LiveAnalysisProduct> analysis;
 {
  std::scoped_lock lock(impl_->mutex_);
  if (!frame.valid() || impl_->state_.frame != frame || impl_->committed_metadata_.frame != frame || !impl_->committed_analysis_ ||
      (impl_->state_.running && impl_->state_.capture.mode == LiveCaptureMode::Editing))
   return {};
  analysis = impl_->committed_analysis_;
 }
 auto image = borrow_matching_visual_product(frame, impl_->worker_);
 if (!image.valid()) return {};
 return {frame, std::move(image), std::move(analysis)};
}
mmltk::frameworks::gpu::BorrowedImageWorkspace LiveSystem::BorrowWorkspace() const { return impl_->worker_.BorrowWorkspace(); }
mmltk::frameworks::gpu::ImageWorkspaceObservation LiveSystem::ObserveWorkspace() const { return impl_->worker_.ObserveWorkspace(); }
void LiveSystem::RequestWorkspace(VisualWorkspaceRequest request) { impl_->worker_.RequestWorkspace(std::move(request)); }
}  // namespace mmltk::controller
namespace mmltk::controller {
void LiveSystem::Input(WorkspaceMouse mouse) {
 std::scoped_lock lock(impl_->mutex_);
 if (impl_->worker_.stopped()) throw contracts::UnavailableError("Live input is unavailable");
 impl_->input_.Accept(std::move(mouse), PresentationSourceKind::Live);
}
void LiveSystem::SetInputPeer(std::uint64_t epoch) {
 std::scoped_lock lock(impl_->mutex_);
 const auto previous = std::exchange(impl_->peer_, epoch);
 impl_->input_.SetPeer(epoch);
 if (previous != epoch && impl_->preview_policy_) {
  impl_->AdvanceRevision();
  impl_->preview_policy_.reset();
  impl_->state_.policy_revision = impl_->state_.revision;
 }
 if (previous && previous != epoch && impl_->state_.running && !impl_->state_.cancellation_requested) impl_->QueueEdit(backend::media::live::CancelLiveCrop{});
}
}  // namespace mmltk::controller
