#include "detail/live_analyzer_worker.h"
#include "detail/live_gpu_pipeline.h"
#include "detail/live_gpu_publication.h"
#include "detail/live_performance.h"
#include "detail/live_raw_frame_cache.h"
#include "live_sample_collector.h"
#include "live_analysis_measurement.h"
#include "detail/live_decision_worker.h"
#include "src/backend/ml/runtime/analysis_activity.h"
#include "src/backend/ml/runtime/analysis_provider.h"
#include "src/backend/ml/runtime/analysis_storage.h"
#include "src/backend/ml/runtime/backend_factory.h"
#include "src/backend/ml/runtime/detector_execution.h"
#include "src/common/system/execution_policy.h"
#include "src/common/types/exception_message.h"
#include "src/frameworks/gpu/cuda/cuda_error.h"
#include "src/frameworks/gpu/cuda/cuda_context_scope.h"
#include "src/frameworks/gpu/cuda/cuda_high_water_allocation.h"
#include "src/frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include "src/common/system/time_utils.h"
#include <cuda_runtime_api.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <exception>
#include <new>
#include "src/frameworks/gpu/image/image_failure.h"
#include <iterator>
#include <limits>
#include <meta>
#include <optional>
#include <span>
#include <spdlog/spdlog.h>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>
import mmltk.common.logging.mmltk_logging;
namespace mmltk::backend::media::live {
namespace runtime = ml::runtime;
namespace {
struct RegionStorage {
 runtime::AnalysisAnnotationStorage output{};
 LiveRetainedCudaStorage storage;
 std::size_t capacity{};
 RegionStorage(int device, const std::shared_ptr<LiveCudaReleaseStatus>& release) : storage(device, release) {}
 void prepare(runtime::AnalysisOutputCapacity limits, runtime::AnalysisRegion area) {
  if (limits.candidates > std::numeric_limits<std::int32_t>::max() || limits.joints > data::catalog::kKeypointsPerClassCapacity || bool(limits.mask_height) != bool(limits.mask_width) ||
      (limits.mask_width && limits.mask_type != runtime::AnalysisElementType::Uint8 && limits.mask_type != runtime::AnalysisElementType::Float16 &&
       limits.mask_type != runtime::AnalysisElementType::Float32))
   throw std::invalid_argument("Live provider output capacity is invalid");
  output = {.source_region = area, .value_capacity = limits.candidates};
  output.keypoint_capacity = limits.joints;
  if (!limits.candidates) return;
  std::size_t total = 0;
  runtime::visit_analysis_planes(output, [&]<std::meta::info>(runtime::AnalysisPlaneRule rule, runtime::AnalysisDeviceBuffer& plane) {
   if (rule.head == runtime::AnalysisPlaneHead::Keypoints && !limits.joints) return;
   if (rule.head == runtime::AnalysisPlaneHead::Masks) {
    if (!limits.mask_width) return;
    if (limits.mask_type == runtime::AnalysisElementType::Uint8 && (limits.mask_width != area.width || limits.mask_height != area.height))
     throw std::invalid_argument("Live byte masks require source resolution");
   }
   constexpr auto maximum = std::numeric_limits<std::size_t>::max();
   if (total > maximum - 7) throw std::length_error("Live analysis alignment exceeds addressable capacity");
   const auto offset = (total + 7U) & ~std::size_t{7};
   plane = rule.describe(limits, offset);
   if (!plane.capacity_bytes || plane.capacity_bytes > maximum - offset) throw std::length_error("Live analysis storage exceeds addressable capacity");
   total = offset + plane.capacity_bytes;
  });
  auto& allocation = storage.handles().allocation;
  if (total > capacity) {
   gpu::ensure_cuda_ok(allocation.AllocateCandidate([total](void*& bytes) { return cudaMalloc(&bytes, total); }).failure, "allocate Live analysis storage");
   gpu::ensure_cuda_ok(allocation.PromoteCandidate([](void* bytes) { return cudaFree(bytes); }).failure, "replace Live analysis storage");
   capacity = total;
   if (auto* activity = runtime::AnalysisActivity::current) ++activity->result_allocations;
  }
  const auto base = reinterpret_cast<std::uintptr_t>(allocation.active());
  runtime::visit_analysis_planes(output, [&]<std::meta::info>(runtime::AnalysisPlaneRule, runtime::AnalysisDeviceBuffer& plane) {
   if (plane.capacity_bytes) plane.address += base;
  });
 }
};
struct AnalysisStorage {
 const int device;
 const std::shared_ptr<LiveCudaReleaseStatus> release;
 std::vector<std::unique_ptr<RegionStorage>> regions;
 std::vector<runtime::AnalysisAnnotationStorage> output;
 std::size_t capacity{};
 std::uint64_t generation{};
 AnalysisStorage(int ordinal, const std::shared_ptr<LiveCudaReleaseStatus>& status) : device(ordinal), release(status) {}
 void prepare(std::span<const std::shared_ptr<runtime::AnalysisProvider>> providers, std::span<const runtime::AnalysisRegion> areas, std::uint64_t configuration) {
  while (regions.size() < areas.size()) regions.push_back(std::make_unique<RegionStorage>(device, release));
  output.resize(areas.size());
  capacity = 0;
  for (std::size_t i = 0; i < areas.size(); ++i) {
   if (generation != configuration || regions[i]->output.source_region != areas[i]) regions[i]->prepare(providers[i]->capacity(areas[i]), areas[i]);
   output[i] = regions[i]->output;
   capacity += regions[i]->capacity;
  }
  generation = configuration;
 }
};
struct AnalysisLane {
 LiveGpuPipeline pipeline;
 std::vector<std::shared_ptr<runtime::AnalysisProvider>> providers;
 std::array<std::uint64_t, runtime::kMaximumAnalysisRegions> observed_generations{};
 std::uint64_t observed_installations{};
 std::vector<cudaStream_t> streams;
 DeviceFrameLease input;
 std::shared_ptr<AnalysisStorage> output;
 runtime::AnalysisCatalog catalog;
};
void observe_input(const DeviceFrameView& frame, runtime::AnalysisTerminal terminal, std::uint64_t generation, std::size_t pool_size, std::size_t output_bytes) noexcept {
 if (frame.capture.source != LiveSource::Screen) return;
 common::logging::observe("live", spdlog::level::trace, [&](auto& log) {
  const char* probe = std::getenv("MMLTK_RUN_WORKSPACE_WAYLAND_MODEL_PIXELS");
  log.trace(R"({{"event":"live.analysis.pool","session":{},"frame":{},"slots":{},"slot_bytes":{}}})", frame.frame.session, frame.frame.sequence, pool_size, output_bytes);
  if (!probe || std::string_view(probe) != "1" || terminal != runtime::AnalysisTerminal::Completed) {
   log.trace(R"({{"event":"live.screen.model_input","session":{},"frame":{},"generation":{},"terminal":{}}})", frame.frame.session, frame.frame.sequence, generation, std::to_underlying(terminal));
   return;
  }
  const auto read = [&](unsigned x, unsigned y) {
   std::array<std::uint8_t, 3> bgr{};
   if (cudaMemcpy(bgr.data(), reinterpret_cast<void*>(frame.pixels + y * frame.pitch_bytes + 3 * x), 3, cudaMemcpyDeviceToHost) != cudaSuccess) return -1;
   if (frame.clean_order == frameworks::gpu::SourceChannels::Rgb) std::swap(bgr[0], bgr[2]);
   return (bgr[2] << 16) | (bgr[1] << 8) | bgr[0];
  };
  log.trace(R"({{"event":"live.screen.model_input","session":{},"frame":{},"generation":{},"terminal":{},"size":[{},{}],"rgb":[{},{},{}]}})", frame.frame.session, frame.frame.sequence, generation,
   std::to_underlying(terminal), frame.width, frame.height, read(0, 0), read(frame.width / 2, frame.height / 2), read(frame.width - 1, frame.height - 1));
 });
}
enum class ForwardStartup : std::uint8_t { Cold, Primed, Steady };
struct AnalysisTiming {
 std::uint64_t installed{}, started{}, ended{};
 void observe(const DeviceFrameView& input, std::uint64_t generation, runtime::AnalysisTerminal terminal, runtime::RuntimeStatus physical, bool cold = false, bool published = false,
  std::uint64_t decided = 0) const {
  common::logging::observe("live", spdlog::level::trace, [&](auto& log) {
   if (started)
    log.trace(
     R"({{"event":"live.analysis.terminal","session":{},"frame":{},"generation":{},"installation":{},"terminal":{},"physical_status":{},"cold":{},"published":{},"started_ns":{},"ended_ns":{}}})",
     input.frame.session, input.frame.sequence, generation, installed, std::to_underlying(terminal), physical, cold, published, started, ended);
   log.trace(R"({{"event":"live.performance.detection","session":{},"frame":{},"produced_ns":{},"started_ns":{},"inference_completed_ns":{},"completed_ns":{},"terminal":{}}})", input.frame.session,
    input.frame.sequence, input.produced_ns, started, ended, decided, std::to_underlying(terminal));
  });
 }
};
void observe_treatment(performance::AnalysisMeasurement::Window& window, const DeviceFrameView& input, const AnalysisLane& lane, std::uint64_t generation, std::uint64_t installed, bool detector,
 std::uint64_t detector_end, std::uint64_t settled) noexcept {
 performance::AnalysisMeasurement::Treatment treatment{
  .capture = input.capture_identity,
  .session = input.arrival.session,
  .model = generation,
  .installation = installed,
  .geometry = input.capture.identity,
  .extent = input.capture.source_extent,
  .sampled = input.capture.sampled,
  .count = static_cast<std::uint32_t>(lane.output->output.size())
 };
 bool complete = detector_end && treatment.count == input.capture.crop_regions.size() && treatment.count <= treatment.crops.size();
 for (std::size_t i = 0; i < std::min<std::size_t>(treatment.count, treatment.crops.size()); ++i) {
  auto& crop = treatment.crops[i];
  const auto& annotation = lane.output->output[i];
  const auto& local = annotation.source_region;
  crop.source = {treatment.sampled.x + local.x, treatment.sampled.y + local.y, local.width, local.height};
  crop.measure_detector = detector;
  crop.provider_generation = lane.observed_generations[i];
  complete &= crop.source.fits_within(treatment.extent) && i < input.capture.crop_regions.size() && crop.source == input.capture.crop_regions[i];
  const auto artifact = lane.providers[i]->catalog().artifact;
  if (artifact && artifact->file) {
   crop.file = artifact->file->sha256;
   crop.file_present = true;
   if (artifact->descriptor) {
    crop.descriptor = *artifact->descriptor;
    crop.descriptor_present = true;
   }
   if (artifact->companion) {
    crop.companion = *artifact->companion;
    crop.companion_present = true;
   }
  } else
   complete = false;
  if (!annotation.ranking) {
   complete = false;
   continue;
  }
  complete &= crop.record_ranking(*annotation.ranking);
 }
 window.observe(treatment, input.arrival, detector_end, settled, complete);
}
struct AnalysisFailure {
 bool capacity{};
 cudaError_t physical = cudaSuccess;
 static AnalysisFailure Classify(const std::exception_ptr& error) noexcept {
  try {
   std::rethrow_exception(error);
  } catch (const std::bad_alloc&) { return {true}; } catch (const gpu::CudaError& failure) {
   return {failure.status() == cudaErrorMemoryAllocation, failure.shared_failure() ? failure.status() : cudaSuccess};
  } catch (const runtime::CudaOperationError& failure) {
   const auto status = static_cast<cudaError_t>(failure.status());
   if (status == cudaErrorMemoryAllocation) return {true};
   return {false, status};
  } catch (const gpu::ImageStreamExecutionFailure& failure) {
   auto physical = runtime::runtime_physical_failure(failure.secondary());
   if (!physical) physical = runtime::runtime_physical_failure(failure.primary());
   return {false, physical ? static_cast<cudaError_t>(physical) : cudaErrorUnknown};
  } catch (const gpu::CudaContextFailure&) { return {false, cudaErrorUnknown}; } catch (...) {
   return {};
  }
 }
};
// An unsettled read retains its exact source planes, pinned destination, event
// and stream together. Collector reservations never enter terminal GPU custody.
class CompactReadback final {
 struct Transfer {
  LiveRetainedCudaStorage storage;
  std::shared_ptr<const LiveDetectionCompletion> source;
  std::shared_ptr<LiveCandidateProduct> destination;
  Transfer(int device, const std::shared_ptr<LiveCudaReleaseStatus>& release) : storage(device, release) {}
 };
 gpu::TerminalCudaRetirementOwner retirement_{1};
 gpu::TerminalCudaRetirementLease custody_ = gpu::ReserveTerminalCudaLease(retirement_);
 const std::shared_ptr<LiveCudaReleaseStatus>& release_;
 std::shared_ptr<Transfer> transfer_;

public:
 CompactReadback(int device, const std::shared_ptr<LiveCudaReleaseStatus>& release) : release_(release), transfer_(std::make_shared<Transfer>(device, release)) {
  auto& h = transfer_->storage.handles();
  gpu::ensure_cuda_ok(cudaStreamCreateWithFlags(&h.stream, cudaStreamNonBlocking), "create Live compact readback stream");
  gpu::ensure_cuda_ok(cudaEventCreateWithFlags(&h.event, cudaEventDisableTiming | cudaEventBlockingSync), "create Live compact readback event");
 }
 void Copy(const std::shared_ptr<LiveDetectionCompletion>& source, const std::shared_ptr<LiveCandidateProduct>& raw) {
  const auto& h = transfer_->storage.handles();
  auto* window = performance::LiveMeasurement::active();
  auto* observation = performance::AnalysisMeasurement::at(window);
  const auto start = observation ? common::system::steady_clock_now_ns() : 0;
  auto [submitted, attempted] = raw->EnqueueDeviceCopy(reinterpret_cast<std::uintptr_t>(h.stream), nullptr, observation ? &observation->readback : nullptr);
  const auto enqueued = observation ? common::system::steady_clock_now_ns() : 0;
  if (observation && enqueued >= start && enqueued < window->end_ns) observation->durations[performance::AnalysisDuration::readback_submission].add(enqueued - start);
  if (attempted || submitted != cudaSuccess) {
   if (submitted == cudaSuccess) submitted = cudaEventRecord(h.event, h.stream);
   if (gpu::cuda_shared_failure(submitted)) release_->record(submitted);
   const auto settled = submitted == cudaSuccess ? cudaEventSynchronize(h.event) : cudaStreamSynchronize(h.stream);
   if (observation) {
    const auto finished = common::system::steady_clock_now_ns();
    if (settled != cudaSuccess || submitted != cudaSuccess) ++observation->readback_failures;
    if (settled == cudaSuccess && finished >= start && finished < window->end_ns) observation->durations[performance::AnalysisDuration::readback_physical_settlement].add(finished - start);
   }
   if (settled != cudaSuccess) {
    transfer_->source = source;
    transfer_->destination = raw;
    release_->record(settled);
    const auto first = release_->status();
    std::move(custody_).Install(gpu::TerminalCudaCustody::Share(std::move(transfer_)), first);
    throw gpu::CudaError(first, "settle Live compact readback");
   }
   if (submitted != cudaSuccess) {
    raw->SettleDeviceCopy();
    throw gpu::CudaError(submitted, "read completed Live candidates");
   }
  }
  raw->CompleteDeviceCopy();
 }
};
}  // namespace
struct LiveAnalyzerWorker::ResultStorage {
 const std::size_t limit;
 const int device;
 const std::shared_ptr<LiveCudaReleaseStatus> release;
 ResultStorage(const LiveDataPlaneConfig& config, int ordinal, const std::shared_ptr<LiveCudaReleaseStatus>& status) : limit(config.result_slot_count()), device(ordinal), release(status) {}
 template <class T>
 struct Slot {
  T value;
  std::atomic_bool idle{true};
  explicit Slot(auto&&... args) : value(std::forward<decltype(args)>(args)...) {}
 };
 // Only the model worker borrows. The last reader may return on any thread.
 // Its frame-specific control block also prevents a weak read from following reuse.
 template <class T>
 static std::shared_ptr<T> borrow(std::vector<std::shared_ptr<Slot<T>>>& slots, auto position, auto&&... args) {
  if (position == slots.end()) position = slots.insert(position, std::make_shared<Slot<T>>(std::forward<decltype(args)>(args)...));
  struct Read {
   std::shared_ptr<Slot<T>> slot;
   ~Read() {
    if constexpr (std::is_same_v<T, LiveCandidateProduct>) slot->value.Reset();  // Release deferred masks before the device slot is sought again.
    slot->idle.store(true, std::memory_order_release);
   }
  };
  auto read = std::make_shared<Read>(*position);
  (*position)->idle.store(false, std::memory_order_relaxed);
  return {std::move(read), &(*position)->value};
 }
 static constexpr auto idle = [](const auto& slot) { return slot->idle.load(std::memory_order_acquire); };
 std::vector<std::shared_ptr<Slot<AnalysisStorage>>> device_slots;
 std::vector<std::shared_ptr<Slot<LiveCandidateProduct>>> compact_slots;
 struct Reservation {
  std::shared_ptr<AnalysisStorage> output;
  std::shared_ptr<LiveCandidateProduct> compact;
  std::size_t slot{};
 };
 Reservation reserve() {
  const auto output = std::ranges::find_if(device_slots, idle);
  const auto compact = std::ranges::find_if(compact_slots, idle);
  if ((output == device_slots.end() && device_slots.size() >= limit) || (compact == compact_slots.end() && compact_slots.size() >= limit)) return {};
  const auto index = static_cast<std::size_t>(output - device_slots.begin());
  return {borrow(device_slots, output, device, release), borrow(compact_slots, compact, LiveCandidateProduct::Storage::Pinned), index};
 }
 void retire_idle() {
  // A returning frame can publish availability before its physical slot reference is destroyed.
  const auto retired = [](const auto& slot) { return idle(slot) && slot.use_count() == 1; };
  std::erase_if(compact_slots, retired);
  std::erase_if(device_slots, retired);
 }
};
LiveAnalyzerWorker::LiveAnalyzerWorker(const LiveDataPlaneConfig& config, std::function<void()> changed, gpu::CudaDeviceOwner device, LivePerformanceTracker* performance)
    : config_(config), changed_(std::move(changed)), device_(device), performance_(performance) {}
LiveAnalyzerWorker::~LiveAnalyzerWorker() { stop(); }
void LiveAnalyzerWorker::InvalidateAdmission() {
 // The stop-aware credit wait never takes the analyzer lock.
 publication_.subscriber = nullptr;
 progress_->install(0);
 admission_.request_stop();
 admission_ = std::stop_source{};
}
void LiveAnalyzerWorker::replace(LiveAnalysisProviderFactory factory, std::shared_ptr<LiveCudaReleaseStatus> release) {
 std::jthread finished;
 std::stop_source previous;
 {
  std::lock_guard replacement_lock(mutex_);
  if (!release || (release_ && release_ != release) || release->status() != cudaSuccess) return;
  release_ = release;
  if (worker_finished_) finished = std::move(worker_);
  previous = std::exchange(installation_, std::stop_source{});
  InvalidateAdmission();
  ++generation_;
  if (performance_) performance_->reset_model();
  completed_ = {};
  paired_ = false;
  revalidate_ = false;
  factory_ = std::move(factory);
  pending_ = factory_ && enabled_ ? latest_ : nullptr;
  state_ = {factory_ ? LiveModelPhase::Preparing : LiveModelPhase::Disabled, {}};
  replace_ = true;
  if (!worker_.joinable() && factory_) {
   worker_finished_ = false;
   worker_ = std::jthread([this, release = std::move(release)](std::stop_token stop) {
    for (;;) {
     std::stop_token installing;
     {
      std::lock_guard lock(mutex_);
      installing = installation_.get_token();
     }
     std::exception_ptr failure;
     try {
      run(stop, release);
     } catch (...) { failure = std::current_exception(); }
     std::lock_guard lock(mutex_);
     const auto physical = release->status();
     if (physical == cudaSuccess && !stop.stop_requested() && replace_ && installing != installation_.get_token()) continue;
     if (failure || physical != cudaSuccess) {
      progress_->install(0);
      state_ = {
       LiveModelPhase::Failed, physical != cudaSuccess
                                ? (failure ? std::string(common::types::exception_message(failure, "Live model failed", "Live model threw a nonstandard exception")) + " / " : std::string{}) +
                                   gpu::CudaError(physical, "Live model worker").what()
                                : std::string(common::types::exception_message(failure, "Live model worker failed", "Live model worker threw a nonstandard exception"))
      };
      completed_ = {};
      paired_ = false;
      pending_.reset();
      factory_ = {};
      replace_ = false;
     }
     worker_finished_ = true;
     break;
    }
    changed_();
   });
  }
 }
 previous.request_stop();
 work_.notify_all();
 changed_();
}
bool LiveAnalyzerWorker::reject(std::uint64_t generation, std::string error) {
 std::stop_source cancelled{std::nostopstate};
 {
  std::lock_guard lock(mutex_);
  if (generation != generation_ || state_.phase != LiveModelPhase::Ready) return false;
  cancelled = installation_;
  InvalidateAdmission();
  ++generation_;
  if (performance_) performance_->reset_model();
  state_ = {LiveModelPhase::Failed, std::move(error)};
  completed_ = {};
  pending_.reset();
  paired_ = false;
  factory_ = {};
  replace_ = true;
 }
 cancelled.request_stop();
 work_.notify_all();
 changed_();
 return true;
}
void LiveAnalyzerWorker::refuse(std::uint64_t generation, std::string detail) {
 {
  std::lock_guard lock(mutex_);
  if (generation != generation_ || state_.error == detail) return;
  state_.error = std::move(detail);
 }
 changed_();
}
void LiveAnalyzerWorker::configure_policy(std::shared_ptr<const LivePolicyRead> next, LiveViewRequest view) {
 if (!next) throw std::invalid_argument("Live decision policy is absent");
 {
  std::lock_guard lock(mutex_);
  if ((policy_ == next || *policy_ == *next) && view_ == view) return;
  policy_ = std::move(next);
  view_ = std::move(view);
  revisit_ = true;
 }
 work_.notify_all();
}
void LiveAnalyzerWorker::configure(bool enabled, LiveDisplaySettings display) {
 {
  std::lock_guard lock(mutex_);
  if (enabled_ == enabled && display_ == display) return;
  if (enabled_ != enabled) {
   InvalidateAdmission();
   ++generation_;
   if (performance_) performance_->reset_model();
   paired_ = false;
   completed_ = {};
   state_.dispatch = {};
   revalidate_ = enabled && state_.phase == LiveModelPhase::Ready;
   pending_ = enabled && state_.phase != LiveModelPhase::Failed ? latest_ : nullptr;
  }
  if (display.confidence != display_.confidence && display.confidence != policy_->inherited_confidence) {
   auto next = std::make_shared<LivePolicyRead>(*policy_);
   next->inherited_confidence = display.confidence;
   policy_ = std::move(next);
   revisit_ = true;
  }
  enabled_ = enabled;
  if (enabled && state_.phase == LiveModelPhase::Ready && !worker_.get_stop_token().stop_requested()) progress_->install(generation_);
  revisit_ |= display.tracking != display_.tracking;
  display_ = display;
  ++display_revision_;
 }
 work_.notify_all();
 changed_();
}
void LiveAnalyzerWorker::reset_input() {
 std::lock_guard lock(mutex_);
 InvalidateAdmission();
 ++generation_;
 if (enabled_ && state_.phase == LiveModelPhase::Ready && !worker_.get_stop_token().stop_requested()) progress_->install(generation_);
 state_.dispatch = {};
 if (performance_) performance_->reset_model();
 completed_ = {};
 latest_.reset();
 pending_.reset();
 paired_ = false;
 work_.notify_all();
}
void LiveAnalyzerWorker::configure_regions(std::span<const VisualRegion> regions, VisualRegion bounds) {
 std::lock_guard lock(mutex_);
 regions_.clear();
 for (const auto& region : regions) regions_.push_back({region.x - bounds.x, region.y - bounds.y, region.width, region.height});
}
void LiveAnalyzerWorker::arrived(capture::SourceArrival arrival) { progress_->arrived(arrival); }
void LiveAnalyzerWorker::offer(DeviceFrameLease frame) {
 LiveGpuPipeline* subscriber{};
 DeviceFrameLease replaced;
 {
  std::lock_guard lock(mutex_);
  if (release_ && release_->status() != cudaSuccess) return;
  subscriber = std::exchange(publication_.subscriber, nullptr);
  if (subscriber) {
   // The GPU must also settle incompatible and pre-arm publications.
   // Holding this read obliges the worker to wait through withdrawal.
   if (progress_->latest().admits(frame->arrival)) latest_ = frame;
   // A refused independent read reaches SourceReady as an uncharged source,
   // which cancels the reserved GPU admission without reading its pixels.
   if (auto retained = LiveRawFrameCache::retain(frame)) frame = std::move(retained);
   publication_.input = frame;
   publication_.start = common::system::steady_clock_now_ns();
  } else {
   if (!progress_->latest().admits(frame->arrival) || (latest_ && latest_->arrival.session == frame->arrival.session && latest_->arrival.ordinal > frame->arrival.ordinal)) {
    performance::SourceMeasurement::record(frame->arrival, performance::SourceDisposition::StalePending);
    return;
   }
   latest_ = frame;
   if (!enabled_ || state_.phase == LiveModelPhase::Disabled || state_.phase == LiveModelPhase::Failed) {
    performance::SourceMeasurement::record(frame->arrival, performance::SourceDisposition::Disabled);
    return;
   }
   if (pending_ && performance_) performance_->model_dropped();
   replaced = std::exchange(pending_, std::move(frame));
  }
 }
 if (subscriber) {
  std::exception_ptr failure;
  try {
   subscriber->SourceReady(frame);
  } catch (...) { failure = std::current_exception(); }
  std::lock_guard lock(mutex_);
  publication_.error = std::move(failure);
  publication_.delivered = true;
 }
 work_.notify_all();
 if (replaced) performance::SourceMeasurement::record(replaced->arrival, performance::SourceDisposition::PendingReplaced);
 if (replaced)
  common::logging::observe("live", spdlog::level::trace, [&](auto& log) {
   const auto id = replaced->frame;
   replaced.reset();
   auto* window = performance::AnalysisMeasurement::at(performance::LiveMeasurement::active());
   const auto start = window ? common::system::steady_clock_now_ns() : 0;
   log.trace(R"({{"event":"live.analysis.replaced","session":{},"frame":{}}})", id.session, id.sequence);
   if (window) window->durations[performance::AnalysisDuration::diagnostic_delivery].add(common::system::steady_clock_now_ns() - start);
  });
}
LiveModelState LiveAnalyzerWorker::state() const {
 std::lock_guard lock(mutex_);
 if (!enabled_) return {};
 auto result = state_;
 result.progress = progress_;
 if (result.phase == LiveModelPhase::Ready) result.generation = generation_;
 return result;
}
bool LiveAnalyzerWorker::display(const LiveAnalyzedInput& input, bool publish) {
 std::lock_guard lock(mutex_);
 if (input.completion && (!input.HasFinalDecisions() || !progress_->latest().admits(input.source()->arrival))) return false;
 if (!input.generation()) return !paired_;
 if (input.display_revision != display_revision_ || (input.decisions && (input.decisions->request != policy_ || input.decisions->view != view_))) return false;
 if (input.decisions && input.decisions->tracking != display_.tracking) return false;
 if (!enabled_ || generation_ != input.generation() || state_.phase != LiveModelPhase::Ready) return false;
 if (publish) paired_ = true;
 return true;
}
LiveAnalyzedInput LiveAnalyzerWorker::latest_completed() const {
 std::lock_guard lock(mutex_);
 auto input = completed_;
 if (input.source() && !progress_->latest().admits(input.source()->arrival)) return {};
 if (input.decisions && (input.decisions->request != policy_ || input.decisions->view != view_)) return {};
 if (input.decisions && input.decisions->tracking != display_.tracking) return {};
 input.display_revision = display_revision_;
 input.display = display_;
 return input;
}
void LiveAnalyzerWorker::cancel() {
 worker_.request_stop();
 std::stop_source install{std::nostopstate};
 {
  std::lock_guard lock(mutex_);
  publication_.subscriber = nullptr;
  progress_->install(0);
  admission_.request_stop();
  install = installation_;
 }
 install.request_stop();
 work_.notify_all();
}
void LiveAnalyzerWorker::stop() {
 cancel();
 if (worker_.joinable()) worker_.join();
 reset_input();
 std::unique_ptr<ResultStorage> retired;
 std::lock_guard lock(mutex_);
 progress_->install(0);
 progress_->arrived({});
 retired = std::move(results_);
 state_ = {};
 release_.reset();
 replace_ = false;
 factory_ = {};
}
struct LiveAnalyzerWorker::DecisionQueue {
 struct Initial {
  std::shared_ptr<LiveDetectionCompletion> completion;
  std::shared_ptr<LiveCandidateProduct> raw;
  LiveSampleCollector::Credit credit;
  std::stop_token installation;
  AnalysisTiming timing;
  ForwardStartup startup;
  [[nodiscard]] std::string_view ReadCandidates(CompactReadback& readback, int device) {
   const auto& input = *completion->pixels_;
   const auto& output = *completion->annotations_;
   raw->PrepareDevice(input.frame, input.width, input.height, output, {completion->annotations_, device});
   readback.Copy(completion, raw);
   completion->candidates_ = raw;
   const auto& admitted = completion->catalog();
   for (const auto& region : output)
    if (region.class_domain != admitted.domain || (region.class_catalog != admitted.catalog && (!region.class_catalog || !admitted.catalog || !region.class_catalog->ordered_equal(*admitted.catalog))))
     return "Live candidate class meaning differs from the admitted model";
   return {};
  }
 };
 std::optional<Initial> initial;
 bool ready{};
 std::exception_ptr failure;
};
void LiveAnalyzerWorker::evaluate_decisions(DecisionQueue& queue, std::stop_token finish, std::stop_token run_stop, const std::shared_ptr<LiveCudaReleaseStatus>& release) {
 const auto& placement = config_.capture.execution->placement;
 try {
  common::system::ScopedExecutionPolicy placement_policy({{config_.decision_cpu}, "live-decision", 0, placement.numa_node, -10, false});
  common::system::LockedWorkerStack stack(placement.numa_node);
  common::logging::observe("live", spdlog::level::trace,
   [&](auto& log) { log.trace(R"({{"event":"live.decision.placement","cpu":{},"numa_node":{},"locked_stack_bytes":{}}})", config_.decision_cpu, placement.numa_node, stack.bytes()); });
  gpu::ResourceOwnerCommandAuthority decision_commands(config_.resource_worker);
  LivePhysicalCudaContext physical(decision_commands.binding(), device_, config_.device_api, release);
  auto context = physical.scope();
  if (!context) throw std::runtime_error("Live decision context unavailable");
  CompactReadback readback(device_.device, release);
  LiveDecisionWorker evaluator(device_.device, *config_.capture.execution, release);
  {
   std::lock_guard lock(mutex_);
   queue.ready = true;
  }
  work_.notify_all();
  for (;;) {
   LiveAnalyzedInput frame;
   DecisionQueue::Initial* initial{};
   std::shared_ptr<const LivePolicyRead> policy;
   LiveViewRequest view;
   {
    std::unique_lock lock(mutex_);
    work_.wait(lock, finish, [&] { return queue.initial || (revisit_ && completed_.source()) || release->status() != cudaSuccess; });
    gpu::ensure_cuda_ok(release->status(), "enter Live decision readback");
    if (queue.initial) {
     initial = &*queue.initial;
     frame.completion = initial->completion;
    } else {
     if (finish.stop_requested()) return;
     revisit_ = false;
     frame = completed_;
     policy = policy_;
     view = view_;
     frame.display = display_;
    }
   }
   std::string refusal;
   bool invalid_output = false;
   if (initial) {
    auto& completion = *initial->completion;
    try {
     refusal = initial->ReadCandidates(readback, device_.device);
    } catch (const std::bad_alloc&) { refusal = "Live compact decision storage is unavailable"; } catch (const std::length_error& error) {
     refusal = error.what();
    } catch (const gpu::CudaError& error) {
     if (error.shared_failure() || release->status() != cudaSuccess) throw;
     refusal = error.what();
     invalid_output = error.status() != cudaErrorMemoryAllocation;
    } catch (const std::invalid_argument& error) {
     refusal = error.what();
     invalid_output = true;
    }
    gpu::ensure_cuda_ok(release->status(), "complete Live compact readback");
    if (!completion.candidates_) initial->raw->Reset();
    std::lock_guard lock(mutex_);
    policy = policy_;
    view = view_;
    frame.display = display_;
   }
   auto* decision_window = initial ? performance::LiveMeasurement::active() : nullptr;
   auto* decision_sample = performance::GpuMeasurement::at(decision_window);
   const auto decision_start = decision_sample ? common::system::steady_clock_now_ns() : 0;
   const bool materialization_refused = initial && !refusal.empty();
   if (refusal.empty()) {
    try {
     // A completed forward may collect under the active segment even while
     // its old provider installation is being retired.
     std::stop_token cancel = finish;
     if (initial) cancel = config_.samples && config_.samples->active() ? run_stop : initial->installation;
     evaluator.Evaluate(frame, policy, cancel, view);
    } catch (const gpu::ImageStreamExecutionFailure&) { throw; } catch (const gpu::CudaContextFailure&) {
     throw;
    } catch (const gpu::CudaError& error) {
     if (error.shared_failure()) throw;
     refusal = error.what();
    } catch (const std::exception& error) { refusal = error.what(); }
   }
   gpu::ensure_cuda_ok(release->status(), "complete Live decision");
   const auto decided = initial && frame.decisions ? common::system::steady_clock_now_ns() : 0;
   if (decision_sample && decided >= decision_start && decided < decision_window->end_ns && initial->timing.started >= decision_window->begin_ns && initial->timing.started < decision_window->end_ns) {
    const auto& completed = *initial->completion;
    decision_sample->decisions.add({{{completed.arrival(), completed.generation(), completed.detector().end_ns}, initial->timing.ended}, decided - decision_start});
   }
   // Called under the analyzer lock only for an initial decision.
   const auto current = [&] {
    return frame.generation() == generation_ && state_.phase == LiveModelPhase::Ready && !replace_ && !initial->installation.stop_requested() && !run_stop.stop_requested();
   };
   {
    std::lock_guard lock(mutex_);
    if (frame.generation() == generation_ && (materialization_refused || policy == policy_) && state_.phase == LiveModelPhase::Ready && !invalid_output)
     state_.error = !refusal.empty() || !frame.decisions ? refusal : frame.decisions->assist_failure;
    if (!initial && refusal.empty() && frame.HasFinalDecisions() && policy == policy_ && view == view_ && completed_.completion == frame.completion) {
     completed_ = std::move(frame);
     ++display_revision_;
    }
    if (initial && decided && performance_ && current()) performance_->detected(frame.source()->produced_ns, decided);
   }
   if (initial) {
    auto& completion = *initial->completion;
    completion.initial_ = frame.decisions;
    completion.refusal_ = std::move(refusal);
    common::logging::observe("live", spdlog::level::trace, [&](auto& log) {
     const auto* decision = completion.initial_.get();
     const auto& geometry = completion.capture();
     const auto matching = std::ranges::count_if(policy->policy.regions, [&](const auto& region) { return region.enabled && region.binding.matches(spatial_binding(geometry)); });
     log.trace(
      R"({{"event":"live.collection.decision","session":{},"frame":{},"model":{},"policy":{},"regions":{},"matching_regions":{},"candidates":{},"background":{},"qualifying":{},"credit":{},"active":{},"refused":{},"refinement_complete":{}}})",
      completion.frame().session, completion.frame().sequence, completion.generation(), policy->edit_revision, policy->policy.regions.size(), matching, decision ? decision->candidates.size() : 0,
      decision ? std::ranges::count(decision->candidates, true, &LiveDecision::background) : 0, decision ? std::ranges::count(decision->candidates, true, &LiveDecision::collect) : 0,
      bool(initial->credit), config_.samples && config_.samples->active(), !completion.refusal_.empty(), decision && decision->refinement_complete);
     if (!decision || policy->policy.regions.empty()) return;
     const auto candidate = std::ranges::find_if(decision->candidates, [](const auto& value) { return value.raw >= value.threshold; });
     if (candidate == decision->candidates.end()) return;
     const auto& region = completion.candidates()->regions()[candidate->region];
     const auto box = (region.proposals_xyxy.empty() ? region.boxes_xyxy : region.proposals_xyxy)[candidate->candidate];
     log.trace(R"({{"event":"live.collection.proposal","session":{},"frame":{},"region":{},"candidate":{},"proposal":[{},{},{},{}],"source_offset":[{},{}]}})", completion.frame().session,
      completion.frame().sequence, candidate->region, candidate->candidate, box[0], box[1], box[2], box[3], geometry.sampled.x + region.source_region.x, geometry.sampled.y + region.source_region.y);
    });
    if (initial->credit) std::move(initial->credit).Complete(initial->completion);
    if (invalid_output) {
     (void)reject(frame.generation(), completion.refusal_);
    } else if (!run_stop.stop_requested() && !initial->installation.stop_requested() && config_.detection_completed) {
     try {
      config_.detection_completed(initial->completion);
     } catch (...) {
      auto error = std::current_exception();
      const auto failure = AnalysisFailure::Classify(error);
      if (failure.physical != cudaSuccess) throw;
      auto detail = std::string(common::types::exception_message(error, "Live model failed", "Live model threw a nonstandard exception"));
      if (failure.capacity)
       refuse(frame.generation(), std::move(detail));
      else
       (void)reject(frame.generation(), std::move(detail));
      frame.decisions.reset();
     }
    }
    bool published = false;
    {
     std::lock_guard lock(mutex_);
     // The newer input may have advanced from pending to the provider stage.
     const auto id = completion.frame();
     const bool newer = latest_ && latest_->frame.session == id.session && latest_->frame.sequence > id.sequence;
     if (frame.HasFinalDecisions() && current() && progress_->latest().admits(completion.pixels_->arrival) && !(initial->startup == ForwardStartup::Cold && newer)) {
      completed_ = std::move(frame);
      revisit_ |= policy != policy_ || view != view_;
      published = true;
     }
    }
    // Release provider credit and wake the drawing worker as soon as the
    // decision is committed. Timing diagnostics only borrow the completion.
    const auto timing = initial->timing;
    const auto startup = initial->startup;
    auto observed = initial->completion;
    {
     std::lock_guard lock(mutex_);
     queue.initial.reset();
    }
    work_.notify_all();
    changed_();
    timing.observe(*observed->pixels_, observed->generation(), runtime::AnalysisTerminal::Completed, runtime::kRuntimeSuccess, startup != ForwardStartup::Steady, published, decided);
    continue;
   }
   changed_();
  }
 } catch (...) {
  auto error = std::current_exception();
  const auto failure = AnalysisFailure::Classify(error);
  if (failure.physical != cudaSuccess) release->record(failure.physical);
  std::stop_source cancel{std::nostopstate};
  {
   std::lock_guard lock(mutex_);
   queue.failure = error;
   queue.initial.reset();
   // A queued replacement already stopped the old wait and installed a fresh
   // admission source. A waiter on this worker exists only after consumption.
   if (!replace_) {
    progress_->install(0);
    admission_.request_stop();
    cancel = installation_;
   }
  }
  cancel.request_stop();
  work_.notify_all();
  changed_();
 }
}
void LiveAnalyzerWorker::run(std::stop_token stop, const std::shared_ptr<LiveCudaReleaseStatus>& release) {
 if (stop.stop_requested() || release->status() != cudaSuccess) return;
 if (!results_) results_ = std::make_unique<ResultStorage>(config_, device_.device, release);
 auto lane = std::make_shared<AnalysisLane>();
 gpu::TerminalCudaRetirementOwner retirement(1);
 auto custody = retirement.Reserve();
 const int device = device_.device;
 gpu::ResourceOwnerCommandAuthority commands(config_.resource_worker);
 LivePhysicalCudaContext cuda(commands.binding(), device_, config_.device_api, release);
 auto scope = cuda.scope();
 if (!scope) throw gpu::CudaError(scope.status(), "enter Live model worker context");
 auto physical_failure = [&](cudaError_t status) {
  progress_->install(0);
  std::move(*custody).Install(gpu::TerminalCudaCustody::Share(std::move(lane)), status);
  release->record(status);
 };
 auto settle = [&] {
  for (const auto stream : lane->streams) {
   const auto status = stream ? cudaStreamSynchronize(stream) : cudaSuccess;
   if (status != cudaSuccess) {
    physical_failure(status);
    return false;
   }
  }
  return true;
 };
 auto retire_provider = [&] {
  if (const auto status = lane->pipeline.Close(); status != cudaSuccess) {
   physical_failure(status);
   return false;
  }
  for (auto& provider : lane->providers) {
   if (provider && !provider->Shutdown()) {
    const auto status = static_cast<cudaError_t>(provider->physical_status());
    physical_failure(status != cudaSuccess ? status : cudaErrorUnknown);
    return false;
   }
  }
  lane->providers.clear();
  lane->output.reset();
  results_->retire_idle();
  return true;
 };
 std::exception_ptr worker_failure;
 try {
  const auto& placement = config_.capture.execution->placement;
  common::system::ScopedExecutionPolicy policy(common::system::ExecutionPolicyRequest::compute_group(placement, "live-analysis"));
  LiveAnalysisProviderFactory installed_factory;
  auto ensure_lanes = [&](std::size_t count, std::stop_token cancelled) {
   while (lane->streams.size() < count) {
    lane->streams.emplace_back();
    gpu::ensure_cuda_ok(cudaStreamCreateWithFlags(&lane->streams.back(), cudaStreamNonBlocking), "create Live crop inference stream");
   }
   if (lane->providers.size() > count) gpu::ensure_cuda_ok(lane->pipeline.Close(), "retire removed Live engines");
   while (lane->providers.size() > count) {
    auto& provider = lane->providers.back();
    if (!provider->Shutdown()) {
     const auto status = provider->physical_status();
     throw gpu::CudaError(status == runtime::kRuntimeSuccess ? cudaErrorUnknown : static_cast<cudaError_t>(status), "retire Live crop engine");
    }
    lane->providers.pop_back();
   }
   while (lane->providers.size() < count) {
    if (cancelled.stop_requested()) throw std::runtime_error("Live model installation cancelled");
    const runtime::BorrowedCommandStream stream{reinterpret_cast<std::uintptr_t>(lane->streams[lane->providers.size()]), true};
    auto provider = lane->providers.empty() ? nullptr : lane->providers.front()->MakeLane(stream, cancelled);
    if (!provider) provider = installed_factory(stream, cancelled);
    if (!provider) throw std::runtime_error("Live analysis provider construction failed");
    if (performance::AnalysisMeasurement::configured()) lane->observed_generations.at(lane->providers.size()) = ++lane->observed_installations;
    lane->providers.push_back(std::move(provider));
    gpu::ensure_cuda_ok(static_cast<cudaError_t>(lane->providers.back()->physical_status()), "prepare Live crop engine");
   }
  };
  const auto origin = std::make_shared<const LiveAnalysisOrigin>(device, *config_.capture.execution, release, config_.policies);
  DecisionQueue decisions;
  std::jthread decision_thread([&](std::stop_token finish) { evaluate_decisions(decisions, finish, stop, release); });
  auto startup = ForwardStartup::Cold;
  std::uint64_t installed{};
  decltype(regions_) regions;
  std::vector<runtime::AnalysisResult> submissions;
  bool prepare_next = false;
  for (;;) {
   LiveAnalysisProviderFactory factory;
   LiveSampleCollector::Credit credit;
   std::stop_token cancelled;
   std::uint64_t generation;
   bool replace, revalidate, await_source = false;
   performance::GpuMeasurement::Admission resources;
   std::optional<runtime::AnalysisActivity::Scope> observation;
   {
    std::unique_lock lock(mutex_);
    const auto active = [&] { return pending_ || (prepare_next && latest_ && enabled_ && state_.phase == LiveModelPhase::Ready); };
    work_.wait(lock, stop, [&] { return decisions.failure || replace_ || revalidate_ || (decisions.ready && !lane->providers.empty() && active()) || release->status() != cudaSuccess; });
    if (stop.stop_requested() || release->status() != cudaSuccess) break;
    if (decisions.failure) std::rethrow_exception(decisions.failure);
    if (performance::GpuMeasurement::at(performance::LiveMeasurement::active())) {
     resources.observed = true;
     observation.emplace(&resources.activity);
    }
    if (!replace_ && !revalidate_ && config_.samples) {
     const auto admission = admission_.get_token();
     lock.unlock();
     const auto reserving = observation ? common::system::steady_clock_now_ns() : 0;
     credit = config_.samples->Reserve(admission);
     if (observation) {
      resources.sample_requested = true;
      resources.sample_ns = common::system::steady_clock_now_ns() - reserving;
     }
     lock.lock();
     if (stop.stop_requested() || admission.stop_requested() || replace_ || !active() || decisions.failure || release->status() != cudaSuccess) continue;
    }
    prepare_next = false;
    replace = std::exchange(replace_, false);
    revalidate = std::exchange(revalidate_, false) && !replace;
    if (revalidate && lane->providers.empty()) continue;
    if (replace)
     factory = std::move(factory_);
    else if (!revalidate) {
     await_source = !pending_;
     if (!await_source && !progress_->latest().admits(pending_->arrival)) {
      performance::SourceMeasurement::record(pending_->arrival, performance::SourceDisposition::StalePending);
      pending_.reset();
      if (performance_) performance_->model_dropped();
      continue;
     }
     lane->input = await_source ? latest_ : std::move(pending_);
    }
    cancelled = revalidate ? admission_.get_token() : installation_.get_token();
    generation = generation_;
    regions = regions_;
   }
   try {
    if (replace) {
     if (!retire_provider()) return;
     if (release->status() != cudaSuccess) break;
     if (!factory) continue;
     const auto preparing = [&](bool active) {
      if (config_.source == LiveSource::Screen)
       common::logging::observe("live", spdlog::level::trace,
        [&](auto& log) { log.trace(R"({{"event":"live.analysis.preparing","generation":{},"active":{},"steady_ns":{}}})", generation, active, common::system::steady_clock_now_ns()); });
     };
     preparing(true);
     try {
      installed = generation;
      installed_factory = std::move(factory);
      ensure_lanes(regions.empty() ? std::max(std::size_t{1}, config_.crop_placements.size()) : regions.size(), cancelled);
     } catch (...) {
      preparing(false);
      throw;
     }
     preparing(false);
     startup = std::ranges::all_of(lane->providers, [](const auto& provider) { return provider->primed(); }) ? ForwardStartup::Primed : ForwardStartup::Cold;
     lane->catalog = lane->providers.front()->catalog();
     const auto& catalog = lane->catalog;
     if (catalog.domain == data::catalog::ClassReferenceDomain::Foreground && !catalog.catalog) throw std::invalid_argument("Live foreground model has no admitted catalog");
     {
      std::lock_guard lock(mutex_);
      if (!cancelled.stop_requested() && !replace_) {
       const auto capacity = lane->providers.front()->capacity({0, 0, 1, 1});
       state_ = {LiveModelPhase::Ready, {}, capacity.mask_width != 0, capacity.joints != 0};
       state_.catalog = catalog;
       if (enabled_ && !stop.stop_requested()) progress_->install(generation_);
      }
     }
     changed_();
     continue;
    }
    if (revalidate) {
     for (const auto& provider : lane->providers) provider->VerifyAdmission(cancelled);
     std::lock_guard lock(mutex_);
     if (cancelled.stop_requested() && enabled_ && !replace_ && state_.phase == LiveModelPhase::Ready) revalidate_ = true;
     continue;
    }
    const auto arrival = lane->input->arrival;
    lane->input = LiveRawFrameCache::retain(std::move(lane->input));
    if (!lane->input) {
     if (!await_source) performance::SourceMeasurement::record(arrival, performance::SourceDisposition::ResultPressure);
     if (performance_ && !await_source) performance_->model_dropped();
     changed_();
     continue;
    }
    if (regions.empty()) regions.push_back({0, 0, lane->input->width, lane->input->height});
    ensure_lanes(regions.size(), cancelled);
    const auto lease_start = observation ? common::system::steady_clock_now_ns() : 0;
    auto [storage, raw, slot] = results_->reserve();
    if (observation) resources.result_ns = common::system::steady_clock_now_ns() - lease_start;
    if (!storage) {
     if (!await_source) performance::SourceMeasurement::record(lane->input->arrival, performance::SourceDisposition::ResultPressure);
     if (performance_ && !await_source) performance_->model_dropped();
     lane->input.reset();
     changed_();
     continue;
    }
    lane->output = std::move(storage);
    lane->output->prepare(lane->providers, regions, generation);
    auto& output = lane->output->output;
    const auto previous_capacity = observation ? raw->capacity_bytes() : 0;
    raw->ReserveReadback(output);
    if (observation && raw->capacity_bytes() > previous_capacity) {
     // This reservation replaces the whole pinned compact buffer on growth.
     ++resources.activity.compact_readback_replacements;
     resources.activity.compact_replacement_bytes += raw->capacity_bytes();
    }
    const auto output_bytes = lane->output->capacity;
    auto& pipeline = lane->pipeline;
    const bool prepared = pipeline.Prepare(lane->input, generation, slot, lane->providers, lane->streams, output);
    std::uint64_t started{};
    if (await_source) {
     Publication next;
     if (prepared && pipeline.CanPublish(lane->input)) {
      // All sample, output, input, scratch and configuration reservations
      // now exist. This arm precedes the incoming producer generation.
      const auto arming = observation ? common::system::steady_clock_now_ns() : 0;
      pipeline.Arm(lane->input);
      if (observation) resources.arm_ns = common::system::steady_clock_now_ns() - arming;
      {
       std::unique_lock lock(mutex_);
       const auto interrupted = [&] { return stop.stop_requested() || pending_ || !enabled_ || generation_ != generation || replace_ || decisions.failure || release->status() != cudaSuccess; };
       if (!interrupted()) {
        publication_.subscriber = &pipeline;
        work_.wait(lock, stop, [&] { return publication_.delivered || interrupted(); });
        publication_.subscriber = nullptr;
        // A grant already checked out has physical custody even if stop,
        // withdrawal or replacement arrived during the producer submission.
        if (publication_.input) work_.wait(lock, [&] { return publication_.delivered; });
        next = std::exchange(publication_, {});
       }
      }
      if (!next.input) pipeline.Withdraw();
     }
     lane->input = std::move(next.input);
     if (!lane->input) {
      lane->output.reset();
      continue;
     }
     if (next.error) std::rethrow_exception(next.error);
     started = next.start;
    } else {
     std::lock_guard lock(mutex_);
     // Setup can include first-use capture. Never start an obsolete input
     // once a more recent compatible generation is waiting.
     if (!enabled_ || generation_ != generation || cancelled.stop_requested() || stop.stop_requested() || !progress_->latest().admits(lane->input->arrival) || (prepared && pending_)) {
      performance::SourceMeasurement::record(lane->input->arrival, enabled_ && generation_ == generation && !cancelled.stop_requested() && !stop.stop_requested()
                                                                    ? performance::SourceDisposition::Superseded
                                                                    : performance::SourceDisposition::PreparationInterrupted);
      lane->input.reset();
      lane->output.reset();
      if (performance_) performance_->model_dropped();
      continue;
     }
    }
    auto& input = *lane->input;
    runtime::AnalysisRequest request{
     .identity = {input.frame.sequence, input.frame.session},
     .captured_ns = input.captured_ns,
     .source =
      {{input.pixels, input.remaining_bytes(), {3, {input.height, input.width, DeviceFrameView::channels}}, runtime::AnalysisElementType::Uint8}, input.pitch_bytes, input.width, input.height,
       DeviceFrameView::channels, device, input.clean_order, input.requested_order},
     .source_ready = {device, reinterpret_cast<std::uintptr_t>(input.ready), reinterpret_cast<std::uintptr_t>(input.stream)},
     .regions = {},
     .annotations = {},
     .cancellation = cancelled,
     .measure_detector = true
    };
    // Reserve the notification before inference so a compact readback refusal
    // can still deliver the exact completed source.
    auto completion = std::shared_ptr<LiveDetectionCompletion>(new LiveDetectionCompletion(lane->input, {lane->output, &output}, origin, generation, lane->catalog));
    if (!started) started = common::system::steady_clock_now_ns();
    if (started)
     common::logging::observe("live", spdlog::level::trace, [&](auto& log) {
      log.trace(
       R"({{"event":"live.analysis.started","session":{},"frame":{},"generation":{},"installation":{},"started_ns":{}}})", input.frame.session, input.frame.sequence, generation, installed, started);
     });
    auto* base = performance::LiveMeasurement::configured();
    auto* sample_window = base ? base->at(started) : nullptr;
    if (performance::AnalysisMeasurement::at(sample_window))
     for (auto& annotation : output) annotation.ranking.emplace();
    // Submit every crop on its own retained stream before observing any completion.
    // The source lease and all outputs remain owned by this frame until every lane settles.
    if (prepared && !await_source) pipeline.Submit(input, lane->streams);
    submissions.clear();
    submissions.reserve(regions.size());
    if (!pipeline.Captured())
     for (std::size_t i = 0; i < regions.size(); ++i) {
      request.prepared_input = prepared ? pipeline.Destination(i) : nullptr;
      request.regions = {&regions[i], 1};
      request.annotations = {&output[i], 1};
      submissions.push_back(lane->providers[i]->Analyze(request));
      if (prepared && submissions.back().terminal() == runtime::AnalysisTerminal::Completed) pipeline.EndBranch(i, lane->streams[i]);
     }
    auto terminal = runtime::AnalysisTerminal::Completed;
    auto physical = runtime::kRuntimeSuccess;
    bool issued = false, released = true, measured = true;
    runtime::DetectorExecution detector{};
    if (pipeline.Captured()) {
     detector = pipeline.Finish(output);
     if (pipeline.disposition() != detail::DeviceFrameDisposition::Completed) {
      // A source already visible before arming can still be the newest
      // pending host candidate. Never requeue superseded generations.
      std::lock_guard lock(mutex_);
      const bool unissued = pipeline.disposition() == detail::DeviceFrameDisposition::Cancelled;
      const bool current = unissued && enabled_ && generation == generation_ && !replace_ && !stop.stop_requested() && !cancelled.stop_requested() && progress_->latest().admits(input.arrival);
      if (current && !pending_) {
       performance::SourceMeasurement::record(input.arrival, performance::SourceDisposition::CancelledRetry);
       pending_ = lane->input;
      } else {
       const bool overtaken = current && pending_ && pending_->arrival.session == input.arrival.session && pending_->arrival.ordinal > input.arrival.ordinal;
       performance::SourceMeasurement::record(input.arrival, unissued && !overtaken ? performance::SourceDisposition::Cancelled : performance::SourceDisposition::Superseded);
       if (performance_) performance_->model_dropped();
      }
      lane->input.reset();
      lane->output.reset();
      continue;
     }
     measured = detector.valid();
     issued = true;
    }
    for (std::size_t i = 0; i < submissions.size(); ++i) {
     auto& result = submissions[i];
     auto& provider = lane->providers[i];
     const bool completed = result.terminal() == runtime::AnalysisTerminal::Completed;
     issued |= completed;
     runtime::DetectorExecution crop{};
     if (completed && !provider->ReleaseAfterCompletion(std::move(result), &crop)) released = false;
     measured &= detector.include(crop);
     if (result.terminal() != runtime::AnalysisTerminal::Completed) terminal = result.terminal();
     auto status = provider->physical_status();
     if (status == runtime::kRuntimeSuccess && !completed) status = cudaStreamSynchronize(lane->streams[i]);
     if (physical == runtime::kRuntimeSuccess) physical = status;
    }
    if (physical != runtime::kRuntimeSuccess || (!released && terminal == runtime::AnalysisTerminal::Completed)) terminal = runtime::AnalysisTerminal::ExecutionFailure;
    if (prepared && !pipeline.Captured() && terminal == runtime::AnalysisTerminal::Completed) pipeline.SettleBranches();
    const auto ended = common::system::steady_clock_now_ns();
    if (base && terminal == runtime::AnalysisTerminal::Completed) {
     if (auto* inventory = performance::AnalysisMeasurement::configured()) inventory->completed.fetch_add(1, std::memory_order_relaxed);
     if (auto* source = performance::AnalysisMeasurement::source(input.arrival)) source->settled.add({{input.arrival, generation, measured ? detector.end_ns : 0}, ended});
    }
    if (auto* ended_window = base ? base->at(ended) : nullptr; ended_window && ended_window == sample_window)
     if (auto* analysis = performance::AnalysisMeasurement::at(ended_window))
      observe_treatment(*analysis, input, *lane, generation, installed, request.measure_detector, terminal == runtime::AnalysisTerminal::Completed && measured ? detector.end_ns : 0, ended);
    const AnalysisTiming timing{installed, started, ended};
    if (terminal == runtime::AnalysisTerminal::Completed) {
     for (auto& annotation : output) annotation.count.SetKnown(annotation.count.value(), annotation.value_capacity);
     std::unique_lock lock(mutex_);
     if (prepared && base && sample_window && base->at(ended) == sample_window) {
      if (measured) resources.forward_ns = detector.end_ns - detector.begin_ns;
      pipeline.Observe(performance::GpuMeasurement::at(sample_window), input, started, output_bytes, {{input.arrival, generation, measured ? detector.end_ns : 0}, ended}, resources);
     }
     if (generation_ == generation && !replace_) {
      const bool launched = state_.dispatch.device_launched;
      if (state_.dispatch != pipeline.facts()) state_.dispatch = pipeline.facts();
      state_.dispatch.device_launched |= launched && state_.dispatch.device_eligible;
      prepare_next = prepared && pipeline.CanPublish(lane->input);
     }
     if (measured) completion->detector_ = detector;
     if (performance_ && generation_ == generation && !replace_ && !cancelled.stop_requested() && !stop.stop_requested()) {
      performance_->inferred(started, ended);
      performance_->detector(input.arrival, completion->detector_);
     }
     // If the preceding decision is still running, this completed forward
     // occupies the provider stage. Nothing may replace it or issue a third.
     work_.wait(lock, [&] { return !decisions.initial || decisions.failure; });
     if (decisions.failure) break;
     decisions.initial.emplace(std::move(completion), std::move(raw), std::move(credit), cancelled, timing, std::exchange(startup, ForwardStartup::Steady));
     // Only an output still owned by the provider stage may be reset during recovery.
     lane->output.reset();
     lock.unlock();
     work_.notify_all();
    } else {
     timing.observe(input, generation, terminal, physical);
    }
    observe_input(input, terminal, generation, results_->device_slots.size(), output_bytes);
    if (physical != runtime::kRuntimeSuccess) {
     physical_failure(static_cast<cudaError_t>(physical));
     return;
    }
    if (issued && !released) {
     if (terminal == runtime::AnalysisTerminal::InvalidInput) throw std::runtime_error("Live analysis survivor count exceeds output capacity");
     throw std::runtime_error("Live provider rejected its completed output");
    }
    if (terminal != runtime::AnalysisTerminal::Completed && terminal != runtime::AnalysisTerminal::Cancelled && terminal != runtime::AnalysisTerminal::Refused)
     throw std::runtime_error("Live analysis submission failed (status " + std::to_string(std::to_underlying(terminal)) + ")");
    changed_();
   } catch (...) {
    auto error = std::current_exception();
    const auto failure = AnalysisFailure::Classify(error);
    if (failure.physical != cudaSuccess) {
     physical_failure(failure.physical);
     std::rethrow_exception(error);
    }
    // A cleanup failure has already transferred custody and recorded its
    // physical status. Keep the original error for the same worker report.
    if (!settle()) std::rethrow_exception(error);
    if (failure.capacity && !replace) {
     refuse(generation, std::string(common::types::exception_message(error, "Live analysis capacity unavailable", "Live allocation refused")));
     lane->output.reset();
     lane->input.reset();
     continue;
    }
    bool retire = false;
    {
     std::lock_guard lock(mutex_);
     if (revalidate && cancelled.stop_requested() && enabled_ && !replace_ && state_.phase == LiveModelPhase::Ready) revalidate_ = true;
     if (!cancelled.stop_requested() && !replace_ && (replace || generation == generation_)) {
      retire = true;
      progress_->install(0);
      state_ = {LiveModelPhase::Failed, std::string(common::types::exception_message(error, "Live model failed", "Live model threw a nonstandard exception"))};
      paired_ = false;
      completed_ = {};
      pending_.reset();
     }
    }
    if (lane->output)
     for (auto& annotation : lane->output->output) annotation.count.Reset();
    if (retire && !retire_provider()) std::rethrow_exception(error);
    changed_();
   }
   lane->output.reset();
   lane->input.reset();
  }
  // Drain an already completed forward even when Stop interrupts model admission.
  decision_thread.request_stop();
  decision_thread.join();
  if (decisions.failure) std::rethrow_exception(decisions.failure);
 } catch (...) { worker_failure = std::current_exception(); }
 // A failed compact read already owns its quarantined storage. Retire this
 // independent provider only on the evidence of its own stream and shutdown.
 if (lane && settle() && retire_provider()) {
  for (const auto stream : lane->streams) {
   if (!stream) continue;
   const auto status = cudaStreamDestroy(stream);
   if (status != cudaSuccess) {
    physical_failure(status);
    break;
   }
  }
 }
 if (worker_failure) std::rethrow_exception(worker_failure);
}
}  // namespace mmltk::backend::media::live
