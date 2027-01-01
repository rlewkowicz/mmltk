#include "detail/live_session_owner.h"
#include "ingress/live_capture.h"
#include "samples/live_sample_collector.h"
#include "common/system/time_utils.h"
#include "timing/live_performance_window.h"
#include "common/system/execution_policy.h"
#include "common/system/capture_worker_placement.h"
#include "common/system/numa_topology.h"
#include "frameworks/gpu/cuda/device_execution.h"
#include <cuda_runtime_api.h>
#include <spdlog/spdlog.h>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>
#include "backend/ml/runtime/analysis_provider.h"
#include "backend/ml/runtime/backend_factory.h"
#include "frameworks/gpu/cuda/cuda_device_scope.h"
#include "frameworks/gpu/cuda/resource_owner_command_authority.h"
import mmltk.common.logging.mmltk_logging;

namespace mmltk::backend::media::live {
/// Use capture service results to distinguish startup custody from physical stop outcomes.
namespace capture = mmltk::backend::media::capture;
/// Resolve GPU placement, device and retirement services for this Live session.
namespace gpu = mmltk::frameworks::gpu;
/// Identify the inference runtime that supplies the limit on analysis regions.
namespace runtime = mmltk::backend::ml::runtime;

LiveMediaDataPlane::LiveMediaDataPlane(LiveDataPlaneConfig config)
    : impl_(std::make_unique<Impl>(std::move(config))) {
}

LiveMediaDataPlane::~LiveMediaDataPlane() = default;

capture::CaptureSessionStartResult LiveMediaDataPlane::start(LiveAnalysisProviders providers,
                                                             std::stop_token stop) {
  return impl_->start(std::move(providers), stop);
}

void LiveMediaDataPlane::set_rate_cap(capture::SourceRate rate) {
  impl_->set_rate_cap(rate);
}

void LiveMediaDataPlane::Impl::set_rate_cap(capture::SourceRate rate) {
  {
    std::lock_guard lock(lifecycle_);
    pending_rate_ = rate;
    wake_pending_ = true;
  }
  wake_condition_.notify_all();
}

void LiveMediaDataPlane::refresh_output() {
  impl_->refresh_output();
}

void LiveMediaDataPlane::Impl::refresh_output() {
  std::lock_guard lock(lifecycle_);
  if (phase_ == PhysicalPhase::Running && published_processing_)
    published_processing_->signal->notify(true);
}

void LiveMediaDataPlane::configure_policy(std::shared_ptr<const LivePolicyRead> policy,
                                          LiveViewRequest view) {
  impl_->configure_policy(std::move(policy), std::move(view));
}

void LiveMediaDataPlane::configure_model(bool enabled, LiveDisplaySettings display,
                                         bool following) {
  impl_->configure_model(enabled, display, following);
}

bool LiveMediaDataPlane::reject_model(std::uint64_t generation, std::string error) {
  return impl_->reject_model(generation, std::move(error));
}

void LiveMediaDataPlane::replace_provider(LiveAnalysisProviders providers) {
  impl_->replace_provider(std::move(providers));
}

LiveModelState LiveMediaDataPlane::model_state() const {
  return impl_->model_state();
}

LiveCaptureFacts LiveMediaDataPlane::capture_facts() const {
  return impl_->capture_facts();
}

capture::Status LiveMediaDataPlane::edit(LiveCropCommand command, std::stop_token withdrawn) {
  return impl_->edit(std::move(command), withdrawn);
}

capture::Status LiveMediaDataPlane::stop() noexcept {
  return impl_->stop();
}

std::shared_ptr<const LivePhysicalTerminal> LiveMediaDataPlane::admitted_run_terminal()
    const noexcept {
  return impl_->admitted_run_terminal();
}

capture::Status LiveMediaDataPlane::first_failure() const {
  return impl_->first_failure();
}

capture::Status LiveMediaDataPlane::no_custody_start_settlement() const {
  return impl_->no_custody_start_settlement();
}

std::optional<PhysicalFrameRevision> LiveMediaDataPlane::newest_revision() const noexcept {
  return impl_->newest_revision();
}

bool LiveMediaDataPlane::try_acquire_output(const PhysicalFrameRevision revision,
                                            LiveCompositeOutputLease* const output) {
  return impl_->try_acquire_output(revision, output);
}

bool LiveMediaDataPlane::request_raw_readback(LiveRawFrameReadback request) {
  return impl_->request_raw_readback(std::move(request));
}

void LiveMediaDataPlane::set_revision_listener(const LiveRevisionListener listener) {
  impl_->set_revision_listener(listener);
}

void LiveMediaDataPlane::set_admitted_run_terminal_listener(
    const LiveAdmittedRunTerminalListener listener) {
  impl_->set_admitted_run_terminal_listener(listener);
}

void LiveMediaDataPlane::publish_manual_overlay(ManualOverlayDocumentSnapshot snapshot) {
  impl_->publish_manual_overlay(std::move(snapshot));
}

void LiveMediaDataPlane::clear_manual_overlay(const std::uint32_t width,
                                              const std::uint32_t height) {
  impl_->clear_manual_overlay(width, height);
}

LiveDataPlaneConfig LiveMediaDataPlane::Impl::Validate(LiveDataPlaneConfig config) {
  if (!config.preferred_crop.valid())
    throw std::invalid_argument("Live capture crop dimensions must be positive");
  if (config.crop_placements.size() > ml::runtime::kMaximumAnalysisRegions)
    throw std::invalid_argument("Live crop layout has too many regions");
  if (config.source != LiveSource::VideoDevice && !config.output_capacity.valid())
    throw std::invalid_argument("Live source requires a receiver capacity");
  if (config.source == LiveSource::VideoDevice && !config.output_capacity.valid())
    config.output_capacity = {config.capture.width, config.capture.height};
  if (!config.policies || !config.resource_worker.valid() || config.capture.cuda_device_index < 0 ||
      config.ingress_slots == 0U || config.raw_history_slots == 0U || config.analysis_slots == 0U ||
      config.composite_slots == 0U || config.manual_overlay_slots == 0U ||
      config.maximum_manual_instances == 0U || !config.manual_overlay_uploads.valid())
    throw std::invalid_argument("Live data plane requires a worker, device, and fixed storage");
  const auto topology = common::system::NumaTopology::Capture();
  if (!config.capture.execution)
    config.capture.execution = gpu::resolve_device_execution(
        config.capture.cuda_device_index, topology,
        mmltk::common::system::bound_memory_node(mmltk::common::system::capture_memory_policy()));
  if (config.capture.execution->device != config.capture.cuda_device_index)
    throw std::invalid_argument("Live placement device mismatch");
  if (config.source == LiveSource::VideoDevice && !common::system::capture_partition_requested()) {
    config.capture.ordinary_pipeline_cpus =
        common::system::performance_core_cpus(topology, config.capture.execution->placement.cpus);
    common::system::exclude_reserved_cpus(config.capture.execution->placement,
                                          config.capture.ordinary_pipeline_cpus);
  }
  const auto decision_core =
      common::system::performance_core_cpus(topology, config.capture.execution->placement.cpus);
  config.decision_cpu = decision_core.front();
  common::system::exclude_reserved_cpus(config.capture.execution->placement, decision_core);
  return config;
}

LiveMediaDataPlane::Impl::Impl(LiveDataPlaneConfig config)
    : config_(Validate(std::move(config))),
      analyzer_(
          config_,
          [this] {
            notify_compositor();
            publish_revision();
          },
          {.device = config_.capture.cuda_device_index,
           .context = this,
           .record_failure = &Impl::RecordCudaFailure},
          &performance_),
      output_callbacks_(config_.composite_slots, this, &Impl::WakeOutputCallback) {
}

LiveMediaDataPlane::Impl::~Impl() {
  static_cast<void>(stop());
  cancellation_.reset();
}

LiveCaptureFacts LiveMediaDataPlane::Impl::capture_facts() const {
  std::lock_guard lock(lifecycle_);
  return facts_;
}

void LiveMediaDataPlane::Impl::replace_provider(LiveAnalysisProviders providers) {
  std::lock_guard changes(model_changes_);
  {
    std::lock_guard lock(lifecycle_);
    if (phase_ != PhysicalPhase::Running || stop_requested_)
      return;
  }
  if (!model_release_)
    return;
  analyzer_.replace(std::move(providers), model_release_);
  // A stationary source may have already handed off its raw frame. Offer
  // it again while the new provider prepares, even if installation fails.
  refresh_output();
}

capture::Status LiveMediaDataPlane::Impl::edit(LiveCropCommand command, std::stop_token withdrawn) {
  // Construct before taking lifecycle_: an already withdrawn token calls back inline.
  std::stop_callback cancellation(withdrawn, [this] { wake(); });
  std::unique_lock lock(lifecycle_);
  if (phase_ != PhysicalPhase::Running || stop_requested_)
    return {capture::StatusCode::kNotRunning, "Live capture is unavailable"};
  if (pending_edit_)
    return {capture::StatusCode::kNotReady, "Live crop change is pending"};
  PendingEdit pending{std::move(command), withdrawn, {}};
  pending_edit_ = &pending;
  wake_pending_ = true;
  wake_condition_.notify_all();
  wake_condition_.wait(lock, [this, &pending] {
    return pending_edit_ != &pending || phase_ != PhysicalPhase::Running || stop_requested_;
  });
  if (pending_edit_ == &pending)
    pending_edit_ = nullptr;
  if (phase_ != PhysicalPhase::Running || stop_requested_)
    return first_failure_.ok()
               ? capture::Status{capture::StatusCode::kNotRunning, "Live capture stopped"}
               : first_failure_;
  return std::move(pending.result);
}

capture::CaptureSessionStartResult LiveMediaDataPlane::Impl::start(LiveAnalysisProviders providers,
                                                                   std::stop_token stop) {
  std::unique_lock lock(lifecycle_);
  if (ingestion_thread_.joinable() || phase_ == PhysicalPhase::Starting ||
      phase_ == PhysicalPhase::Running || phase_ == PhysicalPhase::Closing) {
    return {capture::CaptureSessionStartPhase::NoCustody,
            {capture::StatusCode::kAlreadyRunning, "Live physical data plane is already active"},
            {}};
  }
  performance_.reset();
  facts_ = LiveCaptureFacts::initial(config_.source, config_.crop_placements);
  pending_providers_ = std::move(providers);
  completed_frames_.clear();
  start_result_ = {};
  terminal_.reset();
  first_failure_ = capture::Status::Ok();
  cleanup_cuda_failure_ = cudaSuccess;
  worker_joined_ = false;
  phase_ = PhysicalPhase::Starting;
  startup_ready_ = false;
  wake_pending_ = true;
  transfer_cleanup_ = {};
  pending_edit_ = nullptr;
  source_stop_ = std::stop_source{};
  stop_requested_ = stop.stop_requested();
  close_issued_ = false;
  failure_reported_ = false;
  raw_readback_ = {};
  ingestion_thread_ = std::jthread([this](const std::stop_token worker_stop) { run(worker_stop); });
  lock.unlock();
  cancellation_.emplace(stop, [this] { stop_admission(); });
  lock.lock();
  wake_condition_.wait(lock, [this] { return startup_ready_; });
  return start_result_;
}

void LiveMediaDataPlane::Impl::stop_admission() noexcept {
  std::stop_source source_stop(std::nostopstate);
  {
    std::lock_guard lock(lifecycle_);
    stop_requested_ = true;
    wake_pending_ = true;
    source_stop = source_stop_;
  }
  // Source cancellation wakes the ingestion owner; never call it under lifecycle_.
  source_stop.request_stop();
  wake_condition_.notify_all();
}

void LiveMediaDataPlane::Impl::close_sample_admission() noexcept {
  if (config_.samples)
    config_.samples->Stop();
}

capture::Status LiveMediaDataPlane::Impl::stop() noexcept {
  bool owner_thread = false;
  std::stop_source source_stop(std::nostopstate);
  {
    std::lock_guard lock(lifecycle_);
    if (!ingestion_thread_.joinable()) {
      if (terminal_.has_value())
        return terminal_->status();
      if (!first_failure_.ok())
        return first_failure_;
      return capture::Status::Ok();
    }
    stop_requested_ = true;
    wake_pending_ = true;
    source_stop = source_stop_;
    if (phase_ == PhysicalPhase::Starting || phase_ == PhysicalPhase::Running)
      phase_ = PhysicalPhase::Closing;
    owner_thread = ingestion_thread_.get_id() == std::this_thread::get_id();
  }
  source_stop.request_stop();
  wake_condition_.notify_all();
  close_sample_admission();
  if (owner_thread) {
    std::lock_guard lock(lifecycle_);
    if (terminal_.has_value())
      return terminal_->status();
    return !first_failure_.ok() ? first_failure_ : capture::Status::Ok();
  }
  ingestion_thread_.join();
  std::lock_guard lock(lifecycle_);
  worker_joined_ = true;
  if (terminal_.has_value())
    return terminal_->status();
  if (!first_failure_.ok())
    return first_failure_;
  return capture::Status::Ok();
}

std::shared_ptr<const LivePhysicalTerminal> LiveMediaDataPlane::Impl::admitted_run_terminal()
    const noexcept {
  std::lock_guard lock(lifecycle_);
  if (!terminal_.has_value())
    return nullptr;
  try {
    return std::make_shared<const LivePhysicalTerminal>(*terminal_);
  } catch (...) {
    return nullptr;
  }
}

capture::Status LiveMediaDataPlane::Impl::first_failure() const {
  std::lock_guard lock(lifecycle_);
  if (terminal_.has_value())
    return terminal_->status();
  return first_failure_;
}

capture::Status LiveMediaDataPlane::Impl::no_custody_start_settlement() const {
  std::lock_guard lock(lifecycle_);
  if (!worker_joined_ || !startup_ready_ || !start_result_.valid() || start_result_.has_custody() ||
      phase_ != PhysicalPhase::Terminal || resources_ || !output_callbacks_.idle() ||
      raw_readback_.phase != RawReadbackPhase::Idle)
    return {capture::StatusCode::kNotReady, "Live no-custody startup resources have not settled"};
  if (!transfer_cleanup_.ok())
    return transfer_cleanup_;
  if (cleanup_cuda_failure_ != cudaSuccess)
    return {capture::StatusCode::kCudaError,
            "Live startup CUDA cleanup failed: " +
                std::to_string(static_cast<int>(cleanup_cuda_failure_))};
  return capture::Status::Ok();
}

std::optional<PhysicalFrameRevision> LiveMediaDataPlane::Impl::newest_revision() const noexcept {
  std::lock_guard lock(lifecycle_);
  return phase_ == PhysicalPhase::Running ? completed_frames_.newest_revision() : std::nullopt;
}

bool LiveMediaDataPlane::Impl::try_acquire_output(const PhysicalFrameRevision revision,
                                                  LiveCompositeOutputLease* output) {
  std::unique_lock lock(lifecycle_);
  if (phase_ != PhysicalPhase::Running || !published_processing_ || !output_callbacks_.acquire())
    return false;
  auto& issuing = *published_processing_;
  if (issuing.compositor.try_acquire(
          revision, output, &issuing,
          [](void* context, PhysicalFrameRevision frame) noexcept {
            static_cast<Processing*>(context)->finish_output(frame, true);
          },
          [](void* context, PhysicalFrameRevision frame) noexcept {
            static_cast<Processing*>(context)->finish_output(frame, false);
          })) {
    issuing.acquired[revision.slot] = issuing.compositor.acquired_source(revision);
    ++issuing.readers;
    return true;
  }
  output_callbacks_.release();
  return false;
}

bool LiveMediaDataPlane::Impl::request_raw_readback(LiveRawFrameReadback request) {
  if (!request.valid())
    return false;
  {
    std::lock_guard lock(lifecycle_);
    if (phase_ != PhysicalPhase::Running || !published_processing_ ||
        facts_.mode == LiveCaptureMode::Editing || raw_readback_.phase != RawReadbackPhase::Idle)
      return false;
    for (const auto& frame : published_processing_->acquired)
      if (frame && frame->frame == request.frame) {
        raw_readback_.input = frame;
        break;
      }
    raw_readback_.request.emplace(std::move(request));
    raw_readback_.phase = RawReadbackPhase::Pending;
    wake_pending_ = true;
  }
  wake_condition_.notify_all();
  return true;
}

void LiveMediaDataPlane::Impl::set_revision_listener(const LiveRevisionListener listener) {
  std::lock_guard lock(lifecycle_);
  if (phase_ != PhysicalPhase::Idle)
    throw std::logic_error("Live revision listener must be installed before start");
  revision_listener_ = listener;
}

void LiveMediaDataPlane::Impl::set_admitted_run_terminal_listener(
    const LiveAdmittedRunTerminalListener listener) {
  std::lock_guard lock(lifecycle_);
  if (phase_ != PhysicalPhase::Idle)
    throw std::logic_error("Live terminal listener must be installed before start");
  admitted_run_terminal_listener_ = listener;
}

void LiveMediaDataPlane::Impl::publish_manual_overlay(ManualOverlayDocumentSnapshot snapshot) {
  manual_document_.publish_snapshot(std::move(snapshot));
  notify_compositor();
}

void LiveMediaDataPlane::Impl::clear_manual_overlay(const std::uint32_t width,
                                                    const std::uint32_t height) {
  manual_document_.clear(width, height);
  notify_compositor();
}

void LiveMediaDataPlane::Impl::notify_compositor() noexcept {
  std::lock_guard lock(lifecycle_);
  if (published_processing_)
    published_processing_->signal->notify();
}

void LiveMediaDataPlane::Impl::RecordCudaFailure(void* context,
                                                 const cudaError_t failure) noexcept {
  if (context != nullptr)
    static_cast<Impl*>(context)->record_cuda_failure(failure);
}

void LiveMediaDataPlane::Impl::Processing::finish_output(PhysicalFrameRevision revision,
                                                         bool completed) noexcept {
  {
    std::lock_guard lock(owner.lifecycle_);
    acquired[revision.slot].reset();
  }
  if (completed)
    compositor.complete_output(revision);
  else
    compositor.abandon_output(revision);
  std::lock_guard lock(owner.lifecycle_);
  LiveOutputCallbackGuard callback(owner.output_callbacks_);
  --readers;
}

void LiveMediaDataPlane::Impl::WakeOutputCallback(void* context) noexcept {
  // Release runs under lifecycle_. The final reader cannot signal a destroyed run.
  auto& owner = *static_cast<Impl*>(context);
  owner.wake_pending_ = true;
  owner.wake_condition_.notify_all();
}

void LiveMediaDataPlane::Impl::record_cuda_failure(const cudaError_t failure) noexcept {
  if (failure == cudaSuccess)
    return;
  {
    std::lock_guard lock(lifecycle_);
    if (cleanup_cuda_failure_ == cudaSuccess)
      cleanup_cuda_failure_ = failure;
  }
  capture::Status status;
  try {
    status = {capture::StatusCode::kCudaError,
              "Live CUDA failure " + std::to_string(static_cast<int>(failure))};
  } catch (...) {
    status = {capture::StatusCode::kCudaError, "Live CUDA failure"};
  }
  record_failure(std::move(status));
}

void LiveMediaDataPlane::Impl::record_failure(capture::Status failure) noexcept {
  if (failure.ok())
    return;
  {
    std::lock_guard lock(lifecycle_);
    record_failure_locked(std::move(failure));
  }
  wake_condition_.notify_all();
}

void LiveMediaDataPlane::Impl::record_failure_locked(capture::Status failure) noexcept {
  if (failure.ok())
    return;
  if (first_failure_.ok())
    first_failure_ = std::move(failure);
  wake_pending_ = true;
  if (phase_ == PhysicalPhase::Starting || phase_ == PhysicalPhase::Running)
    phase_ = PhysicalPhase::Closing;
}

void LiveMediaDataPlane::Impl::wake() noexcept {
  {
    std::lock_guard lock(lifecycle_);
    wake_pending_ = true;
  }
  wake_condition_.notify_all();
}

void LiveMediaDataPlane::Impl::publish_revision(bool resource_work) noexcept {
  LiveRevisionListener listener;
  {
    std::lock_guard lock(lifecycle_);
    if (resource_work)
      wake_pending_ = true;
    listener = revision_listener_;
  }
  if (resource_work)
    wake_condition_.notify_all();
  listener();
}

std::optional<LiveMediaDataPlane::Impl::RawReadbackDelivery>
LiveMediaDataPlane::Impl::RawReadbackState::settle_locked(
    RawReadbackPhase expected, std::optional<LiveRawFrameReadbackResult> result) noexcept {
  if (phase != expected || !request)
    return std::nullopt;
  if (phase == RawReadbackPhase::Pending)
    input.reset();
  const auto frame = request->frame;
  if (phase != RawReadbackPhase::Active || !result || !result->valid() || result->frame != frame)
    result = LiveRawFrameReadbackResult{frame, nullptr, 0U, false};
  RawReadbackDelivery delivery{std::move(*request), *result};
  request.reset();
  phase = RawReadbackPhase::Delivered;
  return delivery;
}

void LiveMediaDataPlane::Impl::deliver(std::optional<RawReadbackDelivery> raw) noexcept {
  if (!raw)
    return;
  gpu::ResourceOwnerDeliveryScope delivery_scope;
  if (!delivery_scope)
    std::terminate();
  const bool completed =
      raw->valid() && raw->result.completed && raw->request.destination.size() >= raw->result.bytes;
  const std::size_t bytes = completed ? raw->result.bytes : 0U;
  if (completed)
    std::memcpy(raw->request.destination.data(), raw->result.pixels, bytes);
  raw->request.complete(raw->request.context, raw->request.frame, bytes, completed);
  std::lock_guard lock(lifecycle_);
  if (raw_readback_.phase == RawReadbackPhase::Delivered)
    raw_readback_.phase = RawReadbackPhase::Idle;
}

void LiveMediaDataPlane::Impl::publish_start(capture::CaptureSessionStartResult result) noexcept {
  {
    std::lock_guard lock(lifecycle_);
    if (result.running() && config_.source == LiveSource::VideoDevice) {
      facts_.identity = {result.identity.session, result.identity.generation};
      facts_.source_extent = {config_.capture.width, config_.capture.height};
    }
    try {
      start_result_ = std::move(result);
    } catch (...) {
      start_result_ = {
        capture::CaptureSessionStartPhase::NoCustody,
        {capture::StatusCode::kInternalError, "Live start result publication failed"},
        {}};
    }
    startup_ready_ = true;
    phase_ = start_result_.running()
                 ? (stop_requested_ || !first_failure_.ok() ? PhysicalPhase::Closing
                                                            : PhysicalPhase::Running)
                 : (start_result_.has_custody() ? PhysicalPhase::Closing : PhysicalPhase::Terminal);
  }
  wake_condition_.notify_all();
}

void LiveMediaDataPlane::Impl::publish_terminal(
    std::shared_ptr<const capture::CaptureStopTerminal> capture_terminal) noexcept {
  resources_.reset();
  LiveAdmittedRunTerminalListener listener;
  const LivePhysicalTerminal* published = nullptr;
  {
    std::lock_guard lock(lifecycle_);
    auto cleanup = transfer_cleanup_;
    if (cleanup.ok() && cleanup_cuda_failure_ != cudaSuccess)
      cleanup = {
        capture::StatusCode::kCudaError,
        "Live CUDA retirement failed: " + std::to_string(static_cast<int>(cleanup_cuda_failure_))};
    terminal_.emplace(std::move(capture_terminal), std::move(first_failure_), std::move(cleanup));
    facts_.route_verified = false;
    facts_.phone_pairing.clear();
    facts_.phone_fingerprint.clear();
    phase_ = PhysicalPhase::Terminal;
    listener = admitted_run_terminal_listener_;
    published = &*terminal_;
  }
  if (const auto& run = config_.capture.qualification) {
    const auto& terminal = published->capture_terminal();
    const auto& stats = terminal.final_stats;
    const bool clean = terminal.kind == capture::CaptureStopKind::kRequested &&
                       terminal.status.ok() && published->status().ok() &&
                       published->cleanup_status().ok() && !stats.usb_corrupt_frames &&
                       !stats.short_frames && !stats.requeue_failures &&
                       (config_.source == LiveSource::Screen ||
                        (stats.bytes_captured && stats.filled_frames_published));
    common::logging::observe("live", spdlog::level::debug, [&](auto& log) {
      log.debug(
          R"({{"event":"live.capture.qualification_retired","session":{},"clean":{},"requested":{},"capture_ok":{},"processing_ok":{},"cleanup_ok":{},"usb_corrupt_frames":{},"short_frames":{},"requeue_failures":{},"bytes_captured":{},"published_frames":{}}})",
          terminal.identity.session, clean, terminal.kind == capture::CaptureStopKind::kRequested,
          terminal.status.ok(), published->status().ok(), published->cleanup_status().ok(),
          stats.usb_corrupt_frames, stats.short_frames, stats.requeue_failures,
          stats.bytes_captured, stats.filled_frames_published);
    });
    run->retire(terminal.identity.session, clean);
  }
  wake_condition_.notify_all();
  common::logging::observe("live", spdlog::level::debug, [&](auto& log) {
    log.debug("Live source retired session={} first_failure={} cleanup={}",
              published->capture_terminal().identity.session, published->status().message,
              published->cleanup_status().message);
  });
  listener(*published);
}

void LiveMediaDataPlane::Impl::finish_admitted_run(const std::stop_token stop,
                                                   const bool admission_closing) noexcept {
  auto& r = *resources_;
  std::shared_ptr<const capture::CaptureStopTerminal> terminal;
  std::uint64_t ingress_wake_ns{};
  while (!terminal) {
    try {
      bool close;
      capture::Status failure;
      {
        std::lock_guard lock(lifecycle_);
        close =
            stop_requested_ || stop.stop_requested() || !first_failure_.ok() || admission_closing;
        if (!first_failure_.ok() && !failure_reported_) {
          failure = first_failure_;
          failure_reported_ = true;
        }
      }
      if (close && !close_issued_) {
        if (r.camera) {
          auto status = failure.ok() ? r.camera->request_stop(r.identity)
                                     : r.camera->report_failure(r.identity, std::move(failure));
          if (!status.ok() && status.code != capture::StatusCode::kNotRunning)
            record_failure(std::move(status));
        }
        r.close_admission();
        close_issued_ = true;
      } else if (r.camera && !failure.ok()) {
        const auto status = r.camera->report_failure(r.identity, std::move(failure));
        if (!status.ok() && status.code != capture::StatusCode::kNotRunning)
          record_failure(status);
      }
      if (!close_issued_)
        r.drain(ingress_wake_ns);
      if (r.phone) {
        if (close_issued_)
          terminal = std::make_shared<capture::CaptureStopTerminal>(capture::CaptureStopTerminal{
            .identity = r.identity, .kind = capture::CaptureStopKind::kRequested, .status = {}});
      } else if (r.screen) {
        if (auto status = r.screen->terminal()) {
          const auto operation = r.screen->operation_status();
          if (!operation.ok() || status->code == capture::StatusCode::kPermissionCancelled)
            *status = operation;
          terminal = std::make_shared<capture::CaptureStopTerminal>(capture::CaptureStopTerminal{
            .identity = r.identity,
            .kind = status->ok() ? capture::CaptureStopKind::kRequested
                                 : capture::CaptureStopKind::kOwnerFailure,
            .status = *status});
        }
      } else
        terminal = r.camera->try_take_stop_terminal();
      if (terminal) {
        {
          std::lock_guard lock(lifecycle_);
          phase_ = PhysicalPhase::Closing;
        }
        wake_condition_.notify_all();
        record_failure(terminal->status);
        r.close_admission();
        if (r.camera)
          record_failure(r.camera->finalize_stop(terminal));
        break;
      }
    } catch (const std::exception& error) {
      record_failure({capture::StatusCode::kInternalError, error.what()});
    } catch (...) {
      record_failure({capture::StatusCode::kInternalError, "Live admitted operation failed"});
    }
    std::unique_lock lock(lifecycle_);
    // Window expiry is a publication deadline, including when a source stops
    // producing. Only input and lifecycle notifications drive the resource drain.
    ingress_wake_ns = 0;
    while (!wake_pending_) {
      if (phase_ != PhysicalPhase::Running) {
        wake_condition_.wait(lock, [this] { return wake_pending_; });
        break;
      }
      /// Schedule periodic revision notifications against a monotonic clock when no source wake
      /// arrives.
      using Clock = std::chrono::steady_clock;
      const auto now =
          std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch())
              .count();
      const auto deadline = Clock::time_point(
          std::chrono::nanoseconds(performance::window_end(now) + performance::kTimingPeriodNs));
      if (wake_condition_.wait_until(lock, deadline, [this] { return wake_pending_; })) {
        if (r.camera && common::logging::enabled(spdlog::level::trace))
          ingress_wake_ns = common::system::steady_clock_now_ns();
        break;
      }
      auto listener = revision_listener_;
      lock.unlock();
      listener();
      lock.lock();
    }
    wake_pending_ = false;
  }
  publish_terminal(std::move(terminal));
}

void LiveMediaDataPlane::Impl::run(const std::stop_token stop) noexcept {
  std::optional<mmltk::common::system::ScopedExecutionPolicy> policy;
  bool admitted = false;
  bool admission_closing = false;
  try {
    const auto& placement = config_.capture.execution->placement;
    const bool camera = config_.source == LiveSource::VideoDevice;
    policy.emplace(mmltk::common::system::ExecutionPolicyRequest{
      !config_.capture.ordinary_pipeline_cpus.empty() ? config_.capture.ordinary_pipeline_cpus
                                                      : placement.cpus,
      "live-ingress", camera ? 1U : 0U, placement.numa_node, -10, false, camera ? 10 : 0});
    resources_.emplace(*this, config_);
    LiveAnalysisProviders providers;
    {
      std::lock_guard lock(lifecycle_);
      providers = std::exchange(pending_providers_, {});
    }
    capture::CaptureSessionStartResult admission = resources_->start(std::move(providers));
    if (!admission.has_custody()) {
      record_failure(admission.status);
      resources_.reset();
      publish_start(std::move(admission));
      return;
    }
    admitted = true;
    admission_closing = admission.closing();
    publish_start(std::move(admission));
  } catch (const std::exception& error) {
    record_failure({capture::StatusCode::kInternalError, error.what()});
  } catch (...) {
    record_failure(
        {capture::StatusCode::kInternalError, "Live physical resource construction failed"});
  }
  if (admitted) {
    finish_admitted_run(stop, admission_closing);
    return;
  }
  resources_.reset();
  bool publish = false;
  {
    std::lock_guard lock(lifecycle_);
    publish = !startup_ready_;
    phase_ = PhysicalPhase::Terminal;
  }
  if (publish)
    publish_start({capture::CaptureSessionStartPhase::NoCustody, first_failure(), {}});
}
}  // namespace mmltk::backend::media::live
