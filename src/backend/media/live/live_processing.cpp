#include "detail/live_session_owner.h"
#include "analysis/live_analyzer_worker.h"
#include "timing/live_measurement.h"
#include "live_analysis_measurement.h"
#include "backend/media/capture/capture_transport.h"
#include "frameworks/gpu/cuda/cuda_context_scope.h"
#include "frameworks/gpu/memory/device_dma_pool.h"
#include "frameworks/gpu/memory/device_dma_session.h"
#include "frameworks/gpu/memory/dma_backing.h"
#include "frameworks/gpu/memory/dma_capability.h"
#include "common/types/generation.h"
#include <algorithm>
#include "common/system/execution_policy.h"
#include "frameworks/gpu/cuda/device_execution.h"
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <spdlog/spdlog.h>
#include <drm_fourcc.h>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <system_error>
#include <utility>
import mmltk.common.logging.mmltk_logging;

namespace mmltk::backend::media::live {
namespace {
/// Append the four format characters in least-significant-byte-first order.
void append_fourcc(std::string& format, std::uint32_t code) {
  for (unsigned i = 0; i < 4; ++i)
    format.push_back(static_cast<char>((code >> (i * 8)) & 0xff));
}

/// Throw on lost desktop storage and synchronously recheck exporter registration at the route
/// boundary.
void require_desktop_backing(const gpu::DeviceDmaPool& pool) {
  if (!pool.available())
    throw std::runtime_error("desktop DMA source backing lost: " + pool.capability().reason);
  // The proof can wake ingestion before the pool watcher observes the same
  // revocation. Check the receipt synchronously only at the route boundary.
  if (pool.backing().kind == gpu::SourceBacking::ExporterDmaBuf)
    static_cast<void>(pool.registration_fd());
}

/// Size ingress for compositor, history, analysis and readback retention or preview, rejecting
/// 32-bit overflow.
std::uint32_t ingress_capacity(const LiveDataPlaneConfig& config, bool preview) {
  const auto total =
      std::uint64_t(config.ingress_slots) + config.composite_slots +
      (preview ? 1 : std::uint64_t(config.raw_history_slots) + config.retained_analysis_slots + 4);
  if (total > UINT32_MAX)
    throw std::invalid_argument("Live ingress capacity exceeds its slot range");
  return static_cast<std::uint32_t>(total);
}
}  // namespace

LiveMediaDataPlane::Impl::Processing::Processing(Impl& run, LivePhysicalCudaContext context,
                                                 LiveVideoIngress::CameraTransfers* camera,
                                                 ScreenFrameTransfer* screen_transfer,
                                                 VisualExtent size, bool editing)
    : preview(editing),
      acquired(run.config_.composite_slots),
      owner(run),
      capacity(size),
      cuda(context),
      ingress(camera, size, ingress_capacity(run.config_, editing), cuda, screen_transfer,
              &run.performance_),
      raw_cache(editing ? 0 : run.config_.raw_history_slots, cuda, [&run] { run.wake(); }),
      manual_overlay(!editing ? std::make_unique<LiveManualOverlayWorker>(
                                    run.manual_document_, run.config_.manual_overlay_slots,
                                    size.width, size.height, run.config_.maximum_manual_instances,
                                    run.config_.manual_overlay_uploads, cuda)
                              : nullptr),
      compositor(
          editing ? nullptr : &run.analyzer_, manual_overlay.get(), run.completed_frames_,
          run.config_.composite_slots, size.width, size.height, cuda,
          (screen_transfer && screen_transfer->direct_pool()) ||
                  (camera && camera->format.transport == capture::CaptureTransport::UsbVramDma)
              ? std::optional{run.config_.retained_analysis_slots}
              : std::nullopt) {
  auto wake = [this] {
    owner.wake();
  };
  ingress.set_ready_listener(wake);
  ingress.set_failure_listener(
      [this](capture::Status status) { owner.record_failure(std::move(status)); });
  if (manual_overlay)
    manual_overlay->set_ready_listener([signal = signal] { signal->notify(); });
  compositor.set_completion_listener([signal = signal] { signal->notify(); });
  compositor.set_revision_listener([this] { owner.publish_revision(); });
}

void LiveMediaDataPlane::Impl::Processing::start() {
  ingress.start();
  if (manual_overlay)
    manual_overlay->start();
  compositor.start();
  thread = std::jthread([this](std::stop_token stop) { compose(stop); });
}

void LiveMediaDataPlane::Impl::Processing::compose(std::stop_token stop) {
  try {
    auto& placement = owner.config_.capture.execution->placement;
    common::system::ScopedExecutionPolicy policy(
        {placement.cpus, "live-compose", 2, placement.numa_node, -10, false});
    gpu::ResourceOwnerCommandAuthority commands(owner.config_.resource_worker);
    auto primary = commands.binding().EnterMandatedOwnerThread();
    auto delegated = cuda.delegate(commands.binding());
    if (!primary || !delegated)
      throw std::runtime_error("Live composition worker lacks command authority");
    while (!stop.stop_requested()) {
      DeviceFrameLease raw;
      bool refresh;
      {
        std::unique_lock lock(signal->mutex);
        signal->work.wait(lock, stop, [this] { return signal->dirty; });
        if (stop.stop_requested())
          break;
        signal->dirty = false;
        refresh = std::exchange(signal->refresh, false);
        raw = latest;
      }
      if (refresh)
        compositor.invalidate_submission();
      static_cast<void>(compositor.drain_completions());
      if (manual_overlay)
        static_cast<void>(manual_overlay->render_pending());
      auto input = preview ? LiveAnalyzedInput{} : owner.analyzer_.latest_completed();
      if (!input.source() || !owner.analyzer_.display(input)) {
        if (!raw || (!preview && !owner.analyzer_.display({})))
          continue;
        input = {};
        input.raw_frame = LiveRawFrameCache::retain(std::move(raw));
        if (!input.raw_frame)
          continue;
      }
      static_cast<void>(compositor.process(std::move(input)));
    }
  } catch (const std::exception& error) {
    owner.record_failure({capture::StatusCode::kInternalError, error.what()});
  } catch (...) {
    owner.record_failure({capture::StatusCode::kInternalError, "Live compositor worker failed"});
  }
}

LiveMediaDataPlane::Impl::PhysicalResources::PhysicalResources(Impl& run,
                                                               const LiveDataPlaneConfig& config)
    : owner(run),
      commands(config.resource_worker),
      cuda(commands.binding(),
           {.device = config.capture.cuda_device_index,
            .context = &run,
            .record_failure = &Impl::RecordCudaFailure},
           config.device_api),
      region(config.output_capacity, config.source, config.preferred_crop, config.crop_placements) {
  retired.reserve(config.composite_slots);
}

LiveMediaDataPlane::Impl::PhysicalResources::~PhysicalResources() {
  close_admission();
  owner.analyzer_.stop();
  retired.clear();
  preview.reset();
  cropped.reset();
  camera_transfers.reset();
  if (phone) {
    auto scope = cuda.scope();
    phone.reset();
  }
  cuda.release_status()->detach();
}

capture::CaptureSessionStartResult LiveMediaDataPlane::Impl::PhysicalResources::start(
    LiveAnalysisProviders providers) {
  const auto& config = owner.config_;
  if (!config.capture.selection.valid_order())
    throw std::invalid_argument("unsupported clean channel request");
  {
    std::lock_guard changes(owner.model_changes_);
    owner.model_release_ = cuda.release_status();
    if (std::ranges::any_of(providers, [](const auto& slot) { return bool(slot.create); }))
      owner.analyzer_.replace(std::move(providers), owner.model_release_);
  }
  {
    std::lock_guard lock(owner.lifecycle_);
    if (owner.stop_requested_)
      return {capture::CaptureSessionStartPhase::NoCustody,
              {capture::StatusCode::kPermissionCancelled, "Live start cancelled"},
              {}};
  }
  // USB keeps the original Latest independently of converted history, and
  // needs an original plus a possible conversion to receive the next frame.
  // Desktop writes one destination. Reserve one ordinary slot for files or
  // preimages. Remaining distinct generations are admitted as they escape
  // history, including model, samples, Hold, candidate and display aliases.
  const bool paired = config.source != LiveSource::Screen;
  const auto mandatory = std::uint64_t{config.raw_history_slots} + (paired ? 3U : 1U);
  // Even a single compositor must acquire the next generation before
  // replacing latest, also in preview and with the detector disabled.
  const auto readers = std::max({2U, config.composite_slots, config.retained_analysis_slots});
  const auto independent = static_cast<unsigned>(std::min<std::uint64_t>(
      readers, mandatory + 2 < gpu::kDmaSlots ? gpu::kDmaSlots - 1 - mandatory : 2U));
  const auto capture_windows =
      static_cast<unsigned>(std::min<std::uint64_t>(mandatory + independent, gpu::kDmaSlots + 1U));
  auto arrived = [this](capture::SourceArrival arrival) {
    owner.analyzer_.arrived(arrival);
    performance::AnalysisMeasurement::arrived(arrival);
    owner.performance_.available(arrival);
    owner.publish_revision(false);
  };
  capture::SourceReplacementListener replaced{};
  if (performance::SourceMeasurement::configured()) {
    replaced = [](capture::SourceArrival prior, std::uint64_t produced, std::uint64_t publication,
                  capture::SourceArrival newer) noexcept {
      if (prior.session != newer.session || newer.ordinal <= prior.ordinal)
        return;
      /// Classify same-session replacements by whether the displaced source reached capture
      /// publication.
      using enum performance::SourceDisposition;
      performance::SourceMeasurement::record(prior, publication ? CaptureReplaced : DrainReplaced,
                                             produced, newer.ordinal);
    };
  }
  if (config.source == LiveSource::Screen) {
    auto scope = cuda.scope();
    if (!scope)
      throw std::runtime_error("enter Live screen transfer scope");
    // A fresh worker can report device zero without a current CUDA context.
    // Establish the run's primary context before admitting its source pool.
    if (scope.Record(config.device_api.set(config.device_api.context, cuda.device())) !=
        cudaSuccess)
      throw std::runtime_error("initialize Live screen CUDA context");
    auto route = capture::selected_transport(config.capture.selection.desktop,
                                             std::getenv("MMLTK_DESKTOP_TRANSPORT"));
    if (config.capture.qualification) {
      if (route == capture::DesktopTransport::PipeWire)
        throw std::runtime_error("desktop qualification conflicts with selected comparison route");
      route = capture::DesktopTransport::DesktopVramDma;
    }
    desktop_qualification =
        config.capture.qualification ||
        capture::qualification_attempt(route, std::getenv("MMLTK_QUALIFY_CAPTURE"));
    const bool automatic = route == capture::DesktopTransport::Auto && !desktop_qualification;
    std::optional<gpu::CaptureDmaProof> proof;
    std::stop_source revoked;
    if (route != capture::DesktopTransport::PipeWire &&
        (!desktop_qualification || config.capture.qualification)) {
      auto admission =
          config.capture.inspect(gpu::DmaRoute::Desktop, route != capture::DesktopTransport::Auto);
      const auto& decision = admission.decision;
      if (decision.legacy_permitted) {
        desktop_refusal = decision.capability.reason.substr(0, 512);
        route = capture::DesktopTransport::PipeWire;
      } else if (!decision.admitted && !config.capture.qualification)
        throw std::runtime_error(decision.capability.reason);
      else {
        proof = std::move(admission.proof);
        if (!proof)
          throw std::runtime_error("desktop DMA admission lacks an exporter proof");
        desktop_revoked = revoked.get_token();
        try {
          // A quarantined lease can retain the proof past the worker's lifetime.
          // Only the run-scoped callback may refer back to this owner.
          desktop_observer.emplace(desktop_revoked, [run = &owner, automatic] {
            if (automatic)
              run->wake();
            else
              run->record_failure(
                  {capture::StatusCode::kStreamError, "desktop DMA admission withdrawn"});
          });
          proof->Observe([revoked]() mutable { revoked.request_stop(); });
        } catch (const std::system_error& error) {
          if (!automatic)
            throw;
          desktop_refusal = error.what();
          route = capture::DesktopTransport::PipeWire;
          proof.reset();
        }
      }
    }
    if (!automatic || route != capture::DesktopTransport::PipeWire) {
      try {
        transfer = std::make_unique<ScreenFrameTransfer>(cuda.device(), retirement.owner,
                                                         cuda.release_status(), route,
                                                         capture_windows, independent);
      } catch (const ScreenDmaUnavailable& error) {
        if (!automatic)
          throw;
        desktop_refusal = error.what();
        proof.reset();
      }
    }
    if (!transfer) {
      if (auto status = start_ordinary_desktop(); !status.ok())
        return {capture::CaptureSessionStartPhase::NoCustody, std::move(status), {}};
    }
    common::logging::observe("live", spdlog::level::debug, [&](auto& log) {
      const auto& formats = transfer->dma_formats();
      log.debug(R"({{"event":"live.screen.dma_formats","device":{},"linear_xrgb":{},"pairs":{}}})",
                cuda.device(),
                std::ranges::find(formats, capture::ScreenDmaFormat{DRM_FORMAT_XRGB8888,
                                                                    DRM_FORMAT_MOD_LINEAR}) !=
                    formats.end(),
                formats.size());
    });
    screen = std::make_unique<capture::ScreenCaptureSession>(
        capture::ScreenCaptureOptions{
          .rate_cap = config.capture.rate_cap,
          .dma_formats = transfer->dma_formats(),
          .changed = [this] { owner.wake(); },
          .bus_address = config.screen_bus_address,
          .arrival = arrived,
          .require_dma = !automatic && transfer->direct_pool() != nullptr,
          .bind_dma =
              [qualification = config.capture.qualification](std::string mode) {
                if (qualification)
                  qualification->bind(std::move(mode));
              },
          .withdrawn = revoked.get_token(),
          .proof = std::move(proof),
          .observing = [] { return performance::LiveMeasurement::active() != nullptr; },
          .observe_replacement = replaced},
        owner.source_stop_.get_token());
    identity = screen->identity();
    return {capture::CaptureSessionStartPhase::Running, {}, identity};
  }
  if (config.source == LiveSource::Phone) {
    auto scope = cuda.scope();
    if (!scope || scope.Record(config.device_api.set(config.device_api.context, cuda.device())) !=
                      cudaSuccess)
      throw std::runtime_error("Cannot enter the Live GPU context for phone capture");
    phone = std::make_unique<PhoneCapture>(
        config, cuda,
        [](std::uintptr_t pointer) noexcept { reinterpret_cast<Impl*>(pointer)->wake(); },
        reinterpret_cast<std::uintptr_t>(&owner), std::move(arrived));
    identity = phone->identity();
    std::lock_guard lock(owner.lifecycle_);
    owner.facts_.phone_pairing = phone->pairing();
    owner.facts_.phone_fingerprint = phone->fingerprint();
    return {capture::CaptureSessionStartPhase::Running, {}, identity};
  }
  auto camera_config = config.capture;
  camera_config.capture_windows = capture_windows;
  camera_config.independent_windows = independent;
  camera_config.reserve_conversion =
      !VisualExtent{config.capture.width, config.capture.height}.fits_within(
          config.output_capacity);
  camera_config.arrival = std::move(arrived);
  camera_config.observe_replacement = replaced;
  if (auto* probe = performance::UsbCaptureMeasurement::configured()) {
    camera_config.observe_failure = [probe](const auto& status, bool admitted, bool restored) {
      probe->failed(status, admitted, restored);
    };
    camera_config.observe_admission = [probe](const auto& format) {
      probe->admit(format);
    };
    camera_config.observe_usb_work = [probe](auto kind, auto stamp, auto bytes,
                                             unsigned outstanding) {
      probe->work(kind, stamp, bytes, outstanding);
    };
    camera_config.usb_observing = []() noexcept {
      // Arm before the first participating request, even for a receive
      // crossing the boundary. The observation owner indexes by ingress.
      auto* windows = performance::LiveMeasurement::configured();
      return windows && windows->selected_window() != nullptr;
    };
    camera_config.observe_usb = [probe](const auto& receipt) {
      probe->observe(receipt);
    };
  }
  camera = std::make_unique<capture::CaptureSession>(std::move(camera_config));
  camera->set_state_listener([this] { owner.wake(); });
  camera->set_filled_frame_listener([this] { owner.wake(); });
  auto result = camera->start();
  identity = result.identity;
  return result;
}

void LiveMediaDataPlane::Impl::PhysicalResources::deactivate() noexcept {
  if (!current)
    return;
  {
    std::lock_guard lock(owner.lifecycle_);
    owner.published_processing_ = nullptr;
  }
  current->settle();
  owner.analyzer_.reset_input();
  current = nullptr;
}

void LiveMediaDataPlane::Impl::PhysicalResources::collect_retired() {
  // Each retained graph owns at least one of the run's bounded output leases.
  // Destroy the graph on the issuing worker, outside the lifecycle lock.
  std::erase_if(retired, [this](const auto& graph) {
    {
      std::lock_guard lock(owner.lifecycle_);
      if (graph->readers)
        return false;
    }
    if (current)
      current->ingress.settle_camera_hosts();
    return true;
  });
}

capture::Status LiveMediaDataPlane::Impl::PhysicalResources::activate(
    LiveOutputGeometry output, const LiveCaptureFacts& facts, const capture::ScreenFrame* frame,
    bool permit_capacity_refusal, std::stop_token withdrawn) {
  auto& cached = output.capture.preview ? preview : cropped;
  std::unique_ptr<Processing> candidate;
  DeviceFrameLease retained;
  if (current)
    current->ingress.settle_camera_hosts();
  if (!cached || !output.extent.fits_within(cached->capacity)) {
    try {
      candidate = std::make_unique<Processing>(
          owner, permit_capacity_refusal ? cuda.for_crop_preparation() : cuda,
          camera_transfers.get(), transfer.get(), output.extent, output.capture.preview);
    } catch (const std::bad_alloc&) {
      if (!permit_capacity_refusal)
        throw;
      // Candidate destruction reports physical errors directly to the run.
      // The old graph is still installed. A refused edit never commits facts.
      return {capture::StatusCode::kCapacityRefused,
              "Insufficient memory for the requested Live processing extent"};
    } catch (const gpu::CudaContextFailure& failure) {
      owner.record_failure({capture::StatusCode::kCudaError, failure.what()});
      cuda.Record(cudaErrorUnknown);
      throw;
    }
  }
  if (camera && current && current->preview && !output.capture.preview) {
    // A stationary camera can commit an already converted full-size preview.
    // Acquire its allocation before deactivation releases the old graph.
    try {
      current->ingress.complete_camera(true);
      if (auto newest = current->ingress.take_latest())
        current->offer(std::move(newest));
      std::lock_guard lock(current->signal->mutex);
      if (current->latest && current->latest->capture.identity == output.capture.identity)
        retained = crop_device_frame(current->latest, output.capture);
    } catch (const std::bad_alloc&) {
      if (!permit_capacity_refusal)
        throw;
      return {capture::StatusCode::kCapacityRefused,
              "Insufficient memory for the requested Live crop view"};
    }
  }
  if (frame) {
    auto scope = cuda.scope();
    const auto status = scope ? transfer->prepare(frame->storage, output.extent, withdrawn)
                              : transfer->lose_authority(scope.status());
    if (!status.ok()) {
      if (!(withdrawn.stop_requested() && status.code == capture::StatusCode::kNotReady) &&
          !(permit_capacity_refusal && status.code == capture::StatusCode::kCapacityRefused))
        owner.record_failure(status);
      return status;
    }
  }
  if (withdrawn.stop_requested())
    return {capture::StatusCode::kNotReady, "Live crop change was superseded"};
  deactivate();
  owner.analyzer_.configure_regions(
      facts.regions,
      output.capture.preview && !facts.regions.empty() ? facts.committed : output.capture.sampled,
      facts.routes);
  if (candidate) {
    collect_retired();
    {
      std::lock_guard lock(owner.lifecycle_);
      if (cached && cached->readers)
        retired.push_back(std::move(cached));
    }
    cached = std::move(candidate);
  }
  {
    std::lock_guard lock(owner.lifecycle_);
    if (!owner.first_failure_.ok())
      return owner.first_failure_;
    if (owner.stop_requested_ || (screen && screen->stopping()))
      return {capture::StatusCode::kNotRunning, "Live capture stopped"};
    current = cached.get();
    current->start();
    last_input = 0;
    owner.published_processing_ = current;
  }
  if (retained)
    current->offer(std::move(retained));
  return {};
}

void LiveMediaDataPlane::Impl::PhysicalResources::close_transfer() noexcept {
  if (!transfer) {
    const auto fact = retirement.owner.fact();
    if (fact.terminal)
      cuda.Record(fact.first_failure);
    return;
  }
  auto scope = cuda.scope();
  auto status = scope ? transfer->close() : transfer->lose_authority(scope.status());
  transfer.reset();
  if (!status.ok()) {
    std::lock_guard lock(owner.lifecycle_);
    owner.transfer_cleanup_ = status;
    owner.record_failure_locked(std::move(status));
  }
}

capture::Status LiveMediaDataPlane::Impl::PhysicalResources::start_ordinary_desktop() {
  desktop_observer.reset();
  if (auto failure = owner.first_failure(); !failure.ok())
    return failure;
  if (owner.source_stop_.stop_requested() || (screen && screen->stopping()))
    return {capture::StatusCode::kPermissionCancelled, "Live screen capture stopped"};
  if (!retirement.owner.admission_open() || cuda.release_status()->status() != cudaSuccess)
    throw std::runtime_error("desktop DMA retirement failed");
  if (auto* pool = gpu::DeviceDmaSession::Application().Find(cuda.device()))
    require_desktop_backing(*pool);
  transfer =
      std::make_unique<ScreenFrameTransfer>(cuda.device(), retirement.owner, cuda.release_status());
  return {};
}

bool LiveMediaDataPlane::Impl::PhysicalResources::fallback_desktop(std::string reason) {
  // The original monitor stays open. The direct writer and private pitched
  // receiver use different CUDA contexts, so neither cached graph can be reused.
  if (screen->stopping() || owner.source_stop_.stop_requested() || !owner.first_failure().ok())
    return false;
  auto scope = cuda.scope();
  if (!scope)
    throw std::runtime_error("enter Live screen fallback scope");
  // Finish any pending peer acknowledgment with its original grant intact.
  if (auto settled = transfer->settle(); !settled.ok()) {
    owner.record_failure(std::move(settled));
    return false;
  }
  auto* pool = transfer->direct_pool();
  if (!pool)
    throw std::runtime_error("desktop DMA source backing lost");
  require_desktop_backing(*pool);
  if (!transfer->publication_current())
    throw std::runtime_error("desktop DMA peer mapping lost");
  deactivate();
  {
    std::lock_guard lock(owner.lifecycle_);
    for (auto* graph : {&preview, &cropped})
      if (*graph && (*graph)->readers)
        retired.push_back(std::move(*graph));
  }
  preview.reset();
  cropped.reset();
  if (!transfer->publication_current())
    throw std::runtime_error("desktop DMA publication backing lost during retirement");
  close_transfer();
  if (!start_ordinary_desktop().ok())
    return false;
  desktop_refusal = std::move(reason);
  last_input = 0;
  return true;
}

void LiveMediaDataPlane::Impl::PhysicalResources::close_admission() noexcept {
  // PipeWire retains outstanding read leases while it closes. Cancel permission
  // and new source admission before waiting for downstream GPU work or readers.
  if (screen)
    screen->request_stop();
  if (phone)
    phone->close();
  if (current)
    current->ingress.settle_camera_hosts();
  owner.close_sample_admission();
  {
    std::lock_guard changes(owner.model_changes_);
    owner.model_release_.reset();
    owner.analyzer_.cancel();
  }
  bool withdrew = false;
  const auto source_operation = screen ? screen->operation_status() : capture::Status{};
  {
    std::lock_guard lock(owner.lifecycle_);
    if (owner.phase_ == PhysicalPhase::Running) {
      owner.phase_ = PhysicalPhase::Closing;
      withdrew = true;
    }
    owner.record_failure_locked(source_operation);
  }
  if (withdrew)
    owner.publish_revision();
  deactivate();
  {
    std::unique_lock lock(owner.lifecycle_);
    owner.wake_condition_.wait(lock, [this] { return owner.output_callbacks_.idle(); });
  }
  close_transfer();
}

void LiveMediaDataPlane::Impl::Processing::settle() noexcept {
  ingress.settle_camera_hosts();
  std::optional<RawReadbackDelivery> raw_delivery;
  bool raw_active = false;
  {
    std::lock_guard lock(owner.lifecycle_);
    raw_delivery = owner.raw_readback_.settle_locked(RawReadbackPhase::Pending);
    raw_active = owner.raw_readback_.phase == RawReadbackPhase::Active;
  }
  std::optional<LiveRawFrameReadbackResult> raw_result;
  thread.request_stop();
  signal->work.notify_all();
  if (thread.joinable())
    thread.join();
  latest.reset();
  compositor.stop();
  if (manual_overlay)
    manual_overlay->stop();
  if (raw_active)
    raw_result = raw_cache.settle_raw_readback();
  raw_cache.clear();
  ingress.settle();
  if (raw_active) {
    std::lock_guard lock(owner.lifecycle_);
    raw_delivery = owner.raw_readback_.settle_locked(RawReadbackPhase::Active, raw_result);
  }
  owner.deliver(std::move(raw_delivery));
}

void LiveMediaDataPlane::Impl::Processing::offer(DeviceFrameLease frame) {
  raw_cache.store(frame);
  const auto& config = owner.config_;
  if (config.history_inserted && !preview && config.raw_history_slots)
    config.history_inserted(config.history_reader, frame->frame, frame->capture.identity);
  // Waiting input shares the rolling history's ingress read. The analyzer or
  // raw compositor acquires independent custody only when selecting work;
  // replacing a waiting frame must not consume another retained generation.
  if (!preview) {
    // An idle analyzer may already have a producer graph armed. Submit from
    // this owner on its device even when the worker's prior device differs.
    auto scope = cuda.scope();
    if (!scope)
      return;
    owner.analyzer_.offer(frame);
  }
  {
    std::lock_guard lock(signal->mutex);
    latest = std::move(frame);
    signal->dirty = true;
  }
  signal->work.notify_one();
}

bool LiveMediaDataPlane::Impl::Processing::drain() {
  bool progressed = false;
  std::optional<RawReadbackDelivery> raw_delivery;
  std::optional<LiveRawFrameReadbackWork> raw_work;
  {
    std::lock_guard lock(owner.lifecycle_);
    if (owner.raw_readback_.phase == RawReadbackPhase::Pending) {
      if (owner.phase_ == PhysicalPhase::Running && !owner.stop_requested_ &&
          owner.first_failure_.ok()) {
        owner.raw_readback_.phase = RawReadbackPhase::Active;
        raw_work = LiveRawFrameReadbackWork{owner.raw_readback_.request->frame,
                                            owner.raw_readback_.request->destination.size(),
                                            std::move(owner.raw_readback_.input)};
      } else {
        raw_delivery = owner.raw_readback_.settle_locked(RawReadbackPhase::Pending);
      }
    }
  }
  std::optional<LiveRawFrameReadbackResult> raw_result;
  {
    auto owner_scope = cuda.scope();
    if (!owner_scope) {
      if (raw_work.has_value())
        raw_result = LiveRawFrameReadbackResult{raw_work->frame, nullptr, 0U, false};
    } else {
      raw_result = raw_cache.take_raw_readback_result();
      if (raw_result.has_value())
        progressed = true;
      if (raw_work.has_value()) {
        if (raw_cache.begin_raw_readback(*raw_work)) {
          progressed = true;
        } else {
          raw_result = LiveRawFrameReadbackResult{raw_work->frame, nullptr, 0U, false};
        }
      }
      if (auto frame = ingress.take_latest()) {
        offer(std::move(frame));
        progressed = true;
        if (owner.config_.source == LiveSource::Screen)
          owner.wake();
      }
    }
  }
  if (raw_result && !raw_delivery) {
    std::lock_guard lock(owner.lifecycle_);
    raw_delivery = owner.raw_readback_.settle_locked(RawReadbackPhase::Active, raw_result);
  }
  if (raw_delivery.has_value())
    progressed = true;
  owner.deliver(std::move(raw_delivery));
  return progressed;
}

void LiveMediaDataPlane::Impl::PhysicalResources::capture_step() {
  if (screen && screen->stopping()) {
    close_admission();
    return;
  }
  std::optional<LiveCropCommand> command;
  std::stop_token withdrawn;
  {
    std::lock_guard lock(owner.lifecycle_);
    if (auto* edit = owner.pending_edit_) {
      if (edit->withdrawn.stop_requested()) {
        owner.finish_edit_locked(
            {capture::StatusCode::kNotReady, "Live crop change was superseded"});
        owner.wake_condition_.notify_all();
      } else {
        command = edit->command;
        withdrawn = edit->withdrawn;
      }
    }
  }
  // Edits reacquire the actual retained input, even on a stationary monitor.
  // While PipeWire is replacing a rejected offer, wait for its next buffer.
  bool switched = false;
  if (screen && transfer->automatic_direct()) {
    const bool refused = current && !current->ingress.screen_refusal().empty();
    if (refused || desktop_revoked.stop_requested()) {
      if (!fallback_desktop(refused ? current->ingress.screen_refusal()
                                    : "Desktop DMA admission withdrawn"))
        return;
      switched = true;
    }
  }
  auto lease = screen ? screen->acquire(command ? 0 : last_input) : capture::ScreenFrameLease{};
  const bool authorized =
      screen && region.facts().mode == LiveCaptureMode::Selecting && screen->authorized();
  if (authorized)
    region.authorize();
  // Copy the editable layout and its class lists only for an actual transition.
  std::optional<LiveRegion> change;
  auto observe = [&](const auto&... args) {
    return region.changes(args...) && change.emplace(region).observe(args...);
  };
  bool geometry_changed = false;
  bool phone_frame = false, encoding_changed = false;
  if (phone) {
    const auto previous_size = phone->picture().encoded;
    const auto result = phone->next();
    if (result == PhoneCapture::Result::Disconnected) {
      deactivate();
      region.disconnect_phone();
      {
        std::lock_guard lock(owner.lifecycle_);
        owner.facts_ = region.facts();
        owner.facts_.phone_pairing = phone->pairing();
        owner.facts_.phone_fingerprint = phone->fingerprint();
        if (owner.pending_edit_)
          owner.finish_edit_locked({capture::StatusCode::kNotReady, "Phone disconnected"});
      }
      owner.wake_condition_.notify_all();
      owner.publish_revision();
      return;
    }
    phone_frame = result == PhoneCapture::Result::Frame;
    if (!phone_frame && !command)
      return;
    geometry_changed = phone_frame && observe(identity, phone->picture().extent);
    encoding_changed = phone_frame && phone->picture().encoded != previous_size;
  } else if (screen) {
    geometry_changed = lease && observe(lease.frame().geometry);
  } else {
    if (!camera->running())
      return;
    if (!camera_transfers)
      camera_transfers = std::make_unique<LiveVideoIngress::CameraTransfers>(
          *camera, cuda, owner.config_.ingress_slots, owner.config_.output_capacity,
          [this] { owner.wake(); }, owner.config_.capture.selection.clean_order);
    const auto& format = camera_transfers->format;
    geometry_changed = observe(identity, VisualExtent{format.width, format.height});
  }
  bool retry_geometry = false, prepared_output = false;
  if (command && !change)
    change.emplace(region);
  auto& next = change ? *change : region;
  auto status = command ? next.edit(*command) : capture::Status{};
  const bool reconfigure = (change && next.facts() != region.facts()) || (lease && !current);
  if (lease && transfer->automatic_direct()) {
    const auto& frame = lease.frame();
    std::string reason;
    if (frame.storage == capture::ScreenStorage::SharedMemory)
      reason = "Monitor negotiated shared memory";
    else if (frame.bytes_per_pixel != 4)
      reason = "Direct desktop DMA requires a four-channel source";
    else if (reconfigure) {
      const auto extent = next.output().extent;
      if (std::uint64_t{extent.width} * extent.height * 3 > gpu::kDmaSlotBytes)
        reason = "Desktop image exceeds the direct DMA slot";
    }
    if (!reason.empty()) {
      if (!fallback_desktop(std::move(reason)))
        return;
      switched = true;
    }
  }
  if (lease && !transfer->direct_pool() &&
      lease.frame().storage == capture::ScreenStorage::DmaBuf && transfer->dma_formats().empty()) {
    // The replacement context could not register a GPU copy. Withdraw this
    // offer on the same remote, keeping any pending edit for the next lease.
    if (!lease.reject_dma(
            {capture::StatusCode::kUnsupported, "PipeWire DMA-BUF copy unavailable"}) &&
        !screen->stopping())
      throw std::runtime_error("Monitor refused DMA-BUF renegotiation");
    return;
  }
  if (reconfigure || (switched && lease)) {
    if (screen && !lease)
      return;
    auto prepared = activate(next.output(), next.facts(), lease ? &lease.frame() : nullptr,
                             command && !geometry_changed && current, withdrawn);
    prepared_output = prepared.ok();
    if (!prepared.ok()) {
      change.reset();
      retry_geometry = geometry_changed;
      status = std::move(prepared);
    }
  }
  if (change)
    region = std::move(*change);
  // Reconfiguration may outlive the borrowed input. Keep the retained
  // image for a stationary monitor, or use its latest compatible update.
  bool changed_again = false;
  if (screen && prepared_output) {
    if (auto newest = screen->acquire(lease.frame().sequence)) {
      changed_again = newest.frame().geometry.identity != lease.frame().geometry.identity;
      if (!changed_again)
        lease = std::move(newest);
    }
  }
  const bool format_changed = screen && desktop_format != transfer->completed_format();
  if (format_changed)
    desktop_format = transfer->completed_format();
  if (phone && current && !retry_geometry && (geometry_changed || command))
    phone->request_view(region.output().capture);
  if (authorized || geometry_changed || encoding_changed || command || switched || format_changed) {
    common::logging::observe("live", spdlog::level::debug, [&](auto& log) {
      const auto& f = region.facts();
      log.debug(
          "Live capture session={} coordinates={} editing={} source={}x{} crop=({},{}) {}x{} "
          "command_accepted={}",
          f.identity.session, f.identity.generation, f.mode == LiveCaptureMode::Editing,
          f.source_extent.width, f.source_extent.height, f.committed.x, f.committed.y,
          f.committed.width, f.committed.height, command && status.ok());
    });
    {
      std::lock_guard lock(owner.lifecycle_);
      if (owner.stop_requested_ || !owner.first_failure_.ok() || (screen && screen->stopping()))
        return;
      owner.facts_ = region.facts();
      owner.facts_.cadence = phone    ? phone->cadence()
                             : screen ? screen->rates()
                                      : camera->cadence();
      if (phone) {
        owner.facts_.phone_encoded = phone->picture().encoded;
        owner.facts_.pixel_format = "H.264 · NVDEC";
      }
      if (camera_transfers) {
        const auto& format = camera_transfers->format;
        owner.facts_.link = format.link;
        owner.facts_.transport = format.transport;
        owner.facts_.transport_refusal = format.transport_refusal;
        owner.facts_.qualification_run = format.qualification_run;
        owner.facts_.active_hdmi = format.active_hdmi;
        owner.facts_.route_verified = format.route_verified;
        append_fourcc(owner.facts_.pixel_format, format.pixel_format);
      }
      if (screen) {
        const bool direct = transfer->direct_pool() != nullptr;
        const auto& rejected = transfer->import_refusal();
        owner.facts_.desktop_route(direct, desktop_qualification, desktop_format.storage,
                                   desktop_refusal.empty() || rejected.empty()
                                       ? desktop_refusal
                                       : rejected + ". " + desktop_refusal);
        if (desktop_format.fourcc)
          append_fourcc(owner.facts_.pixel_format, desktop_format.fourcc);
      }
      if (command)
        owner.finish_edit_locked(std::move(status));
    }
    owner.wake_condition_.notify_all();
    owner.publish_revision();
  }
  if (phone_frame && current && !retry_geometry)
    current->ingress.ingest_phone(phone->picture(), region.output(),
                                  owner.config_.capture.selection.clean_order);
  if (!screen)
    return;
  if (changed_again) {
    owner.wake();
    return;
  }
  if (retry_geometry || !current || !lease || lease.frame().sequence <= last_input)
    return;
  {
    std::lock_guard lock(owner.lifecycle_);
    if (owner.stop_requested_ || !owner.first_failure_.ok())
      return;
  }
  const auto frame = common::types::advance_monotonic_identity(next_frame);
  common::logging::observe("live", spdlog::level::trace, [&](auto& log) {
    const auto& f = lease.frame();
    const auto output = region.output();
    const auto& area = output.capture.sampled;
    log.trace(
        R"({{"event":"live.screen.input","session":{},"frame":{},"sequence":{},"coordinates":{},"physical_generation":{},"format_epoch":{},"transport":"{}","fourcc":{},"modifier":{},"transform":{},"neutral":{},"preview":{},"extent":[{},{}],"sampled":[{},{},{},{}]}})",
        identity.session, frame, f.sequence, output.capture.identity.generation,
        f.geometry.identity.generation, f.format_epoch,
        f.storage == capture::ScreenStorage::DmaBuf ? "dma-buf" : "shm", f.format.fourcc,
        f.format.modifier, f.geometry.transform, f.neutral, output.capture.preview,
        output.capture.source_extent.width, output.capture.source_extent.height, area.x, area.y,
        area.width, area.height);
  });
  if (auto* window = performance::LiveMeasurement::active()) {
    const auto& source = lease.frame();
    if (!source.neutral && source.plane_count && source.plane_count <= source.planes.size()) {
      const auto& geometry = source.geometry;
      const auto& visible = geometry.visible;
      const auto stride = static_cast<std::int64_t>(source.planes[0].stride);
      performance::LiveMeasurement::Route route{
        .width = geometry.width(),
        .height = geometry.height(),
        .pixel_format = source.format.fourcc,
        .pitch = static_cast<unsigned>(stride < 0 ? -stride : stride),
        .numerator = source.rate.numerator,
        .denominator = source.rate.denominator,
        .modifier = source.format.modifier,
        .color = source.color,
        .visible = {visible.x, visible.y, visible.width, visible.height},
        .buffer_width = geometry.buffer_width,
        .buffer_height = geometry.buffer_height,
        .transform = geometry.transform,
        .plane_count = source.plane_count,
        .spa_format = source.spa_format,
        .dma = source.storage == capture::ScreenStorage::DmaBuf,
        .bgr = source.bgr,
        .bytes_per_pixel = source.bytes_per_pixel,
        .received = true};
      for (unsigned i = 0; i < source.plane_count; ++i) {
        route.offsets[i] = source.planes[i].offset;
        route.strides[i] = source.planes[i].stride;
      }
      {
        std::lock_guard lock(owner.lifecycle_);
        route.desktop = owner.facts_.desktop_transport.value_or(capture::DesktopTransport::Auto);
        route.qualification_run = owner.facts_.qualification_run;
        route.verified = owner.facts_.route_verified;
      }
      window->observe_route(route);
    }
  }
  const auto sequence = lease.frame().sequence;
  if (current->ingress.ingest_screen(std::move(lease), *transfer, region.output(),
                                     {identity.session, frame}, owner.source_stop_.get_token(),
                                     owner.config_.capture.selection.clean_order)) {
    next_frame = frame;
    last_input = sequence;
    if (sequence > last_sampled_screen) {
      screen_dropped += sequence - last_sampled_screen - 1;
      last_sampled_screen = sequence;
      owner.performance_.capture_dropped(screen_dropped);
    }
  }
}

void LiveMediaDataPlane::Impl::PhysicalResources::drain(std::uint64_t ingress_wake_ns) {
  collect_retired();
  std::optional<capture::SourceRate> cap;
  {
    std::lock_guard lock(owner.lifecycle_);
    cap = std::exchange(owner.pending_rate_, {});
  }
  if (cap) {
    if (screen)
      screen->set_rate_cap(*cap);
    else if (camera)
      camera->set_rate_cap(*cap);
    else if (phone)
      phone->set_rate_cap(*cap);
  }
  const auto rates = phone ? phone->cadence() : screen ? screen->rates() : camera->cadence();
  bool changed;
  {
    std::lock_guard lock(owner.lifecycle_);
    changed = std::exchange(owner.facts_.cadence, rates) != rates;
    if (auto* window = performance::LiveMeasurement::active();
        window && current && camera_transfers) {
      const auto& facts = owner.facts_;
      const auto* format = camera_transfers ? &camera_transfers->format : nullptr;
      window->observe_route({facts.source_extent.width, facts.source_extent.height,
                             format ? format->pixel_format : 0U,
                             format ? format->bytes_per_line : 0U, rates.negotiated.numerator,
                             rates.negotiated.denominator,
                             facts.transport.value_or(capture::CaptureTransport::Auto),
                             facts.desktop_transport.value_or(capture::DesktopTransport::Auto),
                             facts.qualification_run, facts.route_verified, facts.active_hdmi});
    }
  }
  if (changed)
    owner.publish_revision();
  if (current) {
    if (screen)
      current->ingress.complete_screen(*transfer);
    else if (phone)
      current->ingress.complete_phone();
    else
      current->ingress.complete_camera();
  }
  capture_step();
  if (camera)
    owner.performance_.capture_dropped(camera->consumer_drops());
  if (phone)
    owner.performance_.capture_dropped(phone->drops());
  if (current) {
    if (camera) {
      // Leave time for ready slots and control even if the producer recycles
      // camera buffers as quickly as this worker returns them.
      for (std::uint32_t i = 0; i < camera_transfers->format.lease_slots &&
                                current->ingress.ingest_camera(region.output(), ingress_wake_ns,
                                                               owner.source_stop_.get_token());
           ++i) {
      }
    }
    current->drain();
  }
}
}  // namespace mmltk::backend::media::live
