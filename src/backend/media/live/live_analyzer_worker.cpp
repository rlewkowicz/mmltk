#include "detail/live_analyzer_worker.h"
#include "live_sample_collector.h"
#include "detail/live_decision_worker.h"
#include "src/backend/ml/runtime/analysis_provider.h"
#include "src/backend/ml/runtime/backend_factory.h"
#include "src/common/system/execution_policy.h"
#include "src/common/types/exception_message.h"
#include "src/frameworks/gpu/cuda/cuda_error.h"
#include "src/frameworks/gpu/cuda/cuda_context_scope.h"
#include "src/frameworks/gpu/cuda/cuda_high_water_allocation.h"
#include "src/frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include "src/common/system/time_utils.h"
#include <algorithm>
#include <array>
#include <cstdlib>
#include "src/frameworks/gpu/image/image_failure.h"
#include <iterator>
#include <limits>
#include <span>
#include <spdlog/spdlog.h>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>
import mmltk.common.logging.mmltk_logging;
namespace mmltk::backend::media::live {
namespace runtime = ml::runtime;
namespace {
struct AnalysisStorage {
 runtime::AnalysisAnnotationStorage output{};
 LiveRetainedCudaStorage storage;
 std::size_t capacity{};
 AnalysisStorage(int device, const std::shared_ptr<LiveCudaReleaseStatus>& release) : storage(device, release) {}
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
  }
  const auto base = reinterpret_cast<std::uintptr_t>(allocation.active());
  runtime::visit_analysis_planes(output, [&]<std::meta::info>(runtime::AnalysisPlaneRule, runtime::AnalysisDeviceBuffer& plane) {
   if (plane.capacity_bytes) plane.address += base;
  });
 }
};
struct AnalysisLane {
 std::shared_ptr<runtime::AnalysisProvider> provider;
 cudaStream_t stream{};
 DeviceFrameLease input;
 std::shared_ptr<AnalysisStorage> output;
 std::vector<std::shared_ptr<AnalysisStorage>> pool;
 runtime::AnalysisCatalog catalog;
 std::vector<std::shared_ptr<LiveCandidateProduct>> raw_pool;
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
   return (bgr[2] << 16) | (bgr[1] << 8) | bgr[0];
  };
  log.trace(R"({{"event":"live.screen.model_input","session":{},"frame":{},"generation":{},"terminal":{},"size":[{},{}],"rgb":[{},{},{}]}})", frame.frame.session, frame.frame.sequence, generation,
   std::to_underlying(terminal), frame.width, frame.height, read(0, 0), read(frame.width / 2, frame.height / 2), read(frame.width - 1, frame.height - 1));
 });
}
}  // namespace
LiveAnalyzerWorker::LiveAnalyzerWorker(const LiveDataPlaneConfig& config, std::function<void()> changed, gpu::CudaDeviceOwner device, LivePerformanceTracker* performance)
    : config_(config), changed_(std::move(changed)), device_(device), performance_(performance) {}
LiveAnalyzerWorker::~LiveAnalyzerWorker() { stop(); }
void LiveAnalyzerWorker::InvalidateAdmission() {
 // The stop-aware credit wait never takes the analyzer lock.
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
     std::string failure;
     try {
      run(stop, release);
     } catch (const std::exception& error) { failure = error.what(); } catch (...) {
      failure = "Live model worker failed";
     }
     std::lock_guard lock(mutex_);
     if (release->status() == cudaSuccess && !stop.stop_requested() && replace_ && installing != installation_.get_token()) continue;
     if (!failure.empty()) state_ = {LiveModelPhase::Failed, std::move(failure)};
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
void LiveAnalyzerWorker::configure_policy(std::shared_ptr<const LivePolicyRead> next) {
 if (!next) throw std::invalid_argument("Live decision policy is absent");
 {
  std::lock_guard lock(mutex_);
  if (policy_ == next || *policy_ == *next) return;
  policy_ = std::move(next);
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
   pending_ = enabled && state_.phase != LiveModelPhase::Failed ? latest_ : nullptr;
  }
  if (display.confidence != display_.confidence && display.confidence != policy_->inherited_confidence) {
   auto next = std::make_shared<LivePolicyRead>(*policy_);
   next->inherited_confidence = display.confidence;
   policy_ = std::move(next);
   revisit_ = true;
  }
  enabled_ = enabled;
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
 if (performance_) performance_->reset_model();
 completed_ = {};
 latest_.reset();
 pending_.reset();
 paired_ = false;
}
void LiveAnalyzerWorker::offer(DeviceFrameLease frame) {
 {
  std::lock_guard lock(mutex_);
  if (release_ && release_->status() != cudaSuccess) return;
  latest_ = frame;
  if (!enabled_ || state_.phase == LiveModelPhase::Disabled || state_.phase == LiveModelPhase::Failed) return;
  if (pending_ && performance_) performance_->model_dropped();
  if (pending_)
   common::logging::observe("live", spdlog::level::trace, [&](auto& log) {
    const auto id = pending_->frame;
    log.trace(R"({{"event":"live.analysis.replaced","session":{},"frame":{}}})", id.session, id.sequence);
   });
  pending_ = std::move(frame);
 }
 work_.notify_all();
}
LiveModelState LiveAnalyzerWorker::state() const {
 std::lock_guard lock(mutex_);
 if (!enabled_) return {};
 auto result = state_;
 if (result.phase == LiveModelPhase::Ready) result.generation = generation_;
 return result;
}
bool LiveAnalyzerWorker::display(const LiveAnalyzedInput& input, bool publish) {
 std::lock_guard lock(mutex_);
 if (!input.generation()) return !paired_;
 if (input.display_revision != display_revision_ || (input.decisions && input.decisions->request != policy_)) return false;
 if (!enabled_ || generation_ != input.generation() || state_.phase != LiveModelPhase::Ready) return false;
 if (publish) paired_ = true;
 return true;
}
LiveAnalyzedInput LiveAnalyzerWorker::latest_completed() const {
 std::lock_guard lock(mutex_);
 auto input = completed_;
 if (input.decisions && input.decisions->request != policy_) return {};
 input.display_revision = display_revision_;
 input.display = display_;
 return input;
}
void LiveAnalyzerWorker::cancel() {
 worker_.request_stop();
 std::stop_source install{std::nostopstate};
 {
  std::lock_guard lock(mutex_);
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
 std::lock_guard lock(mutex_);
 state_ = {};
 release_.reset();
 replace_ = false;
 factory_ = {};
}
struct LiveAnalyzerWorker::DecisionQueue {
 struct Initial {
  LiveAnalyzedInput& frame;
  std::string refusal{};
  std::stop_token cancel;
  std::shared_ptr<const LivePolicyRead> policy{};
 };
 Initial* initial{};
 std::exception_ptr failure;
};
void LiveAnalyzerWorker::evaluate_decisions(DecisionQueue& queue, std::stop_token finish, const std::shared_ptr<LiveCudaReleaseStatus>& release) {
 const auto& placement = config_.capture.execution->placement;
 try {
  gpu::ResourceOwnerCommandAuthority decision_commands(config_.resource_worker);
  LivePhysicalCudaContext physical(decision_commands.binding(), device_, config_.device_api, release);
  auto context = physical.scope();
  if (!context) throw std::runtime_error("Live decision context unavailable");
  common::system::ScopedExecutionPolicy placement_policy({placement.cpus, "live-decision", 0, placement.numa_node, -10, false});
  LiveDecisionWorker evaluator(device_.device, *config_.capture.execution, release);
  for (;;) {
   DecisionQueue::Initial* initial;
   LiveAnalyzedInput retained;
   std::shared_ptr<const LivePolicyRead> policy;
   {
    std::unique_lock lock(mutex_);
    work_.wait(lock, finish, [&] { return queue.initial || (revisit_ && completed_.source()); });
    if (finish.stop_requested()) return;
    policy = policy_;
    initial = queue.initial;
    if (!initial) {
     revisit_ = false;
     retained = completed_;
    }
   }
   auto& frame = initial ? initial->frame : retained;
   std::string refusal;
   try {
    evaluator.Evaluate(frame, policy, initial ? initial->cancel : finish);
   } catch (const gpu::ImageStreamExecutionFailure&) { throw; } catch (const gpu::CudaContextFailure&) {
    throw;
   } catch (const gpu::CudaError& error) {
    if (error.shared_failure()) throw;
    refusal = error.what();
   } catch (const std::exception& error) { refusal = error.what(); }
   {
    std::lock_guard lock(mutex_);
    if (frame.generation() == generation_ && policy == policy_ && state_.phase == LiveModelPhase::Ready) state_.error = refusal;
    if (initial) {
     initial->refusal = std::move(refusal);
     initial->policy = std::move(policy);
     queue.initial = nullptr;
     work_.notify_all();
    } else if (refusal.empty() && policy == policy_ && completed_.completion == retained.completion) {
     completed_ = std::move(retained);
     ++display_revision_;
    }
   }
   changed_();
  }
 } catch (...) {
  auto error = std::current_exception();
  try {
   std::rethrow_exception(error);
  } catch (const gpu::CudaError& failure) {
   if (failure.shared_failure()) release->record(failure.status());
  } catch (const gpu::CudaContextFailure&) { release->record(cudaErrorUnknown); } catch (const gpu::ImageStreamExecutionFailure&) {
   release->record(cudaErrorUnknown);
  } catch (...) {}
  {
   std::lock_guard lock(mutex_);
   queue.failure = error;
   queue.initial = nullptr;
  }
  work_.notify_all();
  changed_();
 }
}
void LiveAnalyzerWorker::run(std::stop_token stop, const std::shared_ptr<LiveCudaReleaseStatus>& release) {
 if (stop.stop_requested() || release->status() != cudaSuccess) return;
 auto lane = std::make_shared<AnalysisLane>();
 gpu::TerminalCudaRetirementOwner retirement(1);
 auto custody = retirement.Reserve();
 const int device = device_.device;
 gpu::ResourceOwnerCommandAuthority commands(config_.resource_worker);
 LivePhysicalCudaContext cuda(commands.binding(), device_, config_.device_api, release);
 auto scope = cuda.scope();
 if (!scope) return;
 auto physical_failure = [&](cudaError_t status) {
  std::move(*custody).Install(gpu::TerminalCudaCustody::Share(std::move(lane)), status);
  cuda.Record(status);
 };
 auto settle = [&](LiveCandidateProduct* unpublished = nullptr) {
  const auto status = lane->stream ? cudaStreamSynchronize(lane->stream) : cudaSuccess;
  if (status != cudaSuccess) {
   physical_failure(status);
   return false;
  }
  if (unpublished) {
   unpublished->SettleDeviceCopy();
   unpublished->Reset();
  }
  return true;
 };
 auto retire_provider = [&] {
  if (lane->provider && !lane->provider->Shutdown()) {
   const auto status = static_cast<cudaError_t>(lane->provider->physical_status());
   physical_failure(status != cudaSuccess ? status : cudaErrorUnknown);
   return false;
  }
  lane->provider.reset();
  std::erase_if(lane->raw_pool, [](const auto& slot) { return slot.use_count() == 1; });
  lane->pool.clear();
  return true;
 };
 try {
  const auto& placement = config_.capture.execution->placement;
  common::system::ScopedExecutionPolicy policy({placement.cpus, "live-analysis", 0, placement.numa_node, -10, false});
  if (const auto status = cudaStreamCreateWithFlags(&lane->stream, cudaStreamNonBlocking); status != cudaSuccess) {
   physical_failure(status);
   return;
  }
  const auto origin = std::make_shared<const LiveAnalysisOrigin>(device, *config_.capture.execution, release, config_.policies);
  DecisionQueue decisions;
  std::jthread decision_thread([&](std::stop_token finish) { evaluate_decisions(decisions, finish, release); });
  bool first_success = true;
  std::uint64_t installed{};
  for (;;) {
   LiveAnalysisProviderFactory factory;
   std::stop_token cancelled;
   std::uint64_t generation;
   bool replace;
   {
    std::unique_lock lock(mutex_);
    work_.wait(lock, stop, [&] { return decisions.failure || replace_ || (lane->provider && pending_) || release->status() != cudaSuccess; });
    if (stop.stop_requested() || release->status() != cudaSuccess) break;
    if (decisions.failure) std::rethrow_exception(decisions.failure);
    if (!replace_ && config_.samples) {
     const auto admission = admission_.get_token();
     lock.unlock();
     const auto ready = config_.samples->WaitForCredit(admission);
     lock.lock();
     if (!ready || stop.stop_requested() || admission.stop_requested() || replace_ || !pending_ || decisions.failure || release->status() != cudaSuccess) continue;
    }
    replace = std::exchange(replace_, false);
    if (replace)
     factory = std::move(factory_);
    else
     lane->input = std::move(pending_);
    cancelled = installation_.get_token();
    generation = generation_;
   }
   LiveCandidateProduct* unpublished = nullptr;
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
      first_success = true;
      installed = generation;
      lane->provider = factory({reinterpret_cast<std::uintptr_t>(lane->stream), true}, cancelled);
     } catch (...) {
      preparing(false);
      throw;
     }
     preparing(false);
     if (!lane->provider) throw std::runtime_error("Live analysis provider construction failed");
     if (const auto status = lane->provider->physical_status(); status != runtime::kRuntimeSuccess) {
      physical_failure(static_cast<cudaError_t>(status));
      return;
     }
     lane->catalog = lane->provider->catalog();
     const auto& catalog = lane->catalog;
     if (catalog.domain == data::catalog::ClassReferenceDomain::Foreground && !catalog.catalog) throw std::invalid_argument("Live foreground model has no admitted catalog");
     {
      std::lock_guard lock(mutex_);
      if (!cancelled.stop_requested() && !replace_) {
       const auto capacity = lane->provider->capacity({0, 0, 1, 1});
       state_ = {LiveModelPhase::Ready, {}, capacity.mask_width != 0, capacity.joints != 0};
       state_.catalog = catalog;
      }
     }
     changed_();
     continue;
    }
    auto& input = *lane->input;
    const auto slot_limit = std::size_t(config_.analysis_slots) + config_.composite_slots + config_.retained_analysis_slots;
    for (auto& raw : lane->raw_pool)
     if (raw.use_count() == 1 && raw->ready()) raw->Reset();
    auto available = std::ranges::find_if(lane->pool, [](const auto& p) { return p.use_count() == 1; });
    if (available == lane->pool.end()) {
     if (lane->pool.size() == slot_limit) {
      if (performance_) performance_->model_dropped();
      lane->input.reset();
      changed_();
      continue;
     }
     lane->pool.push_back(std::make_shared<AnalysisStorage>(device, release));
     available = std::prev(lane->pool.end());
    }
    lane->output = *available;
    const runtime::AnalysisRegion region{0, 0, input.width, input.height};
    lane->output->prepare(lane->provider->capacity(region), region);
    auto& output = lane->output->output;
    runtime::AnalysisRequest request{
     .identity = {input.frame.sequence, input.frame.session},
     .captured_ns = input.captured_ns,
     .source = {{input.pixels, input.remaining_bytes(), {3, {input.height, input.width, DeviceFrameView::channels}}, runtime::AnalysisElementType::Uint8}, input.pitch_bytes, input.width, input.height, DeviceFrameView::channels, device},
     .source_ready = {device, reinterpret_cast<std::uintptr_t>(input.ready), reinterpret_cast<std::uintptr_t>(input.stream)},
     .regions = {&region, 1},
     .annotations = {&output, 1},
     .cancellation = cancelled
    };
    // Reserve the notification before inference so a compact readback refusal
    // can still deliver the exact completed source.
    auto completion = std::shared_ptr<LiveDetectionCompletion>(new LiveDetectionCompletion(lane->input, {lane->output, &output}, origin, generation, lane->catalog));
    const auto started = common::system::steady_clock_now_ns();
    if (started)
     common::logging::observe("live", spdlog::level::trace, [&](auto& log) {
      log.trace(
       R"({{"event":"live.analysis.started","session":{},"frame":{},"generation":{},"installation":{},"started_ns":{}}})", input.frame.session, input.frame.sequence, generation, installed, started);
     });
    auto result = lane->provider->Analyze(request);
    const bool issued = result.terminal() == runtime::AnalysisTerminal::Completed;
    auto physical = lane->provider->physical_status();
    const bool released = issued && physical == runtime::kRuntimeSuccess && lane->provider->ReleaseAfterCompletion(std::move(result));
    if (issued) physical = lane->provider->physical_status();
    auto terminal = result.terminal();
    if (physical != runtime::kRuntimeSuccess || (issued && !released && terminal == runtime::AnalysisTerminal::Completed)) terminal = runtime::AnalysisTerminal::ExecutionFailure;
    if (terminal == runtime::AnalysisTerminal::Cancelled || terminal == runtime::AnalysisTerminal::Refused) {
     physical = cudaStreamSynchronize(lane->stream);
     if (physical != runtime::kRuntimeSuccess) terminal = runtime::AnalysisTerminal::ExecutionFailure;
    }
    const auto ended = common::system::steady_clock_now_ns();
    std::uint64_t decided{};
    bool cold = false, published = false;
    if (terminal == runtime::AnalysisTerminal::Completed) {
     const auto current = [&] { return generation_ == generation && !replace_ && !cancelled.stop_requested() && !stop.stop_requested(); };
     {
      std::lock_guard lock(mutex_);
      if (performance_ && current()) performance_->inferred(started, ended);
     }
     output.count.SetKnown(output.count.value(), output.value_capacity);
     cold = std::exchange(first_success, false);
     LiveAnalyzedInput initial{.completion = completion};
     try {
      auto free_raw = std::ranges::find_if(lane->raw_pool, [](const auto& slot) { return slot.use_count() == 1; });
      if (free_raw == lane->raw_pool.end()) {
       if (lane->raw_pool.size() == slot_limit) throw std::length_error("Live compact candidate storage is occupied");
       free_raw = lane->raw_pool.insert(free_raw, std::make_shared<LiveCandidateProduct>(LiveCandidateProduct::Storage::Pinned));
      }
      unpublished = free_raw->get();
      auto& raw = *unpublished;
      raw.PrepareDevice(input.frame, input.width, input.height, std::span{&output, 1}, {completion->annotations_, device});
      gpu::ensure_cuda_ok(raw.EnqueueDeviceCopy(reinterpret_cast<std::uintptr_t>(lane->stream)), "read completed Live candidates");
      if (!settle()) return;
      raw.CompleteDeviceCopy();
      // Weak readers must expire with this frame before the pool can rewrite its slot.
      auto read_owner = std::make_shared<std::shared_ptr<const LiveCandidateProduct>>(*free_raw);
      completion->candidates_ = {std::move(read_owner), &raw};
      unpublished = nullptr;
     } catch (const std::bad_alloc&) { completion->refusal_ = "Live compact decision storage is unavailable"; } catch (const std::length_error& e) {
      completion->refusal_ = e.what();
     } catch (const gpu::CudaError& e) {
      if (e.status() != cudaErrorMemoryAllocation) throw;
      completion->refusal_ = e.what();
     } catch (const std::invalid_argument& error) {
      if (config_.samples) {
       completion->refusal_ = error.what();
       config_.samples->Complete(completion);
      }
      throw;
     }
     if (completion->candidates()) {
      const auto& admitted = completion->catalog();
      if (output.class_domain != admitted.domain ||
          (output.class_catalog != admitted.catalog && (!output.class_catalog || !admitted.catalog || !output.class_catalog->ordered_equal(*admitted.catalog))))
       completion->refusal_ = "Live candidate class meaning differs from the admitted model";
     } else {
      if (!settle(std::exchange(unpublished, nullptr))) return;
     }
     if (!completion->refusal_.empty()) refuse(generation, completion->refusal_);
     // A provider change can cancel its installation after this forward physically
     // completed. Finish its collection decision under the analyzer lifetime.
     const bool collecting = config_.samples && config_.samples->active();
     DecisionQueue::Initial decision_request{.frame = initial, .cancel = collecting ? stop : cancelled};
     if (completion->refusal_.empty()) {
      std::unique_lock lock(mutex_);
      if (decisions.failure) std::rethrow_exception(decisions.failure);
      decisions.initial = &decision_request;
      work_.notify_all();
      work_.wait(lock, [&] { return decisions.initial != &decision_request; });
      if (decisions.failure) std::rethrow_exception(decisions.failure);
     }
     completion->initial_ = initial.decisions;
     if (!decision_request.refusal.empty()) completion->refusal_ = std::move(decision_request.refusal);
     if (initial.decisions) {
      decided = common::system::steady_clock_now_ns();
      std::lock_guard lock(mutex_);
      if (performance_ && current()) performance_->detected(input.produced_ns, decided);
     }
     if (config_.samples) config_.samples->Complete(completion);
     if (!stop.stop_requested() && !cancelled.stop_requested() && config_.detection_completed) config_.detection_completed(completion);
     std::lock_guard lock(mutex_);
     const bool newer_pending = pending_ && pending_->frame.session == input.frame.session && pending_->frame.sequence > input.frame.sequence;
     if (initial.decisions && current() && !(cold && newer_pending)) {
      completed_ = std::move(initial);
      revisit_ |= policy_ != decision_request.policy;
      if (revisit_) work_.notify_all();
      published = true;
     }
    }
    if (started)
     common::logging::observe("live", spdlog::level::trace, [&](auto& log) {
      log.trace(
       R"({{"event":"live.analysis.terminal","session":{},"frame":{},"generation":{},"installation":{},"terminal":{},"physical_status":{},"cold":{},"published":{},"started_ns":{},"ended_ns":{}}})",
       input.frame.session, input.frame.sequence, generation, installed, std::to_underlying(terminal), physical, cold, published, started, ended);
     });
    common::logging::observe("live", spdlog::level::trace, [&](auto& log) {
     log.trace(R"({{"event":"live.performance.detection","session":{},"frame":{},"produced_ns":{},"started_ns":{},"inference_completed_ns":{},"completed_ns":{},"terminal":{}}})", input.frame.session,
      input.frame.sequence, input.produced_ns, started, ended, decided, std::to_underlying(terminal));
    });
    observe_input(input, terminal, generation, lane->pool.size(), lane->output->capacity);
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
    bool refused = false;
    try {
     std::rethrow_exception(error);
    } catch (const std::bad_alloc&) { refused = true; } catch (const gpu::CudaError& failure) {
     refused = failure.status() == cudaErrorMemoryAllocation;
     if (failure.shared_failure()) {
      physical_failure(failure.status());
      return;
     }
    } catch (const runtime::CudaOperationError& failure) {
     const auto status = static_cast<cudaError_t>(failure.status());
     refused = status == cudaErrorMemoryAllocation;
     if (!refused) {
      physical_failure(status);
      return;
     }
    } catch (const gpu::ImageStreamExecutionFailure&) {
     physical_failure(cudaErrorUnknown);
     return;
    } catch (const gpu::CudaContextFailure&) {
     physical_failure(cudaErrorUnknown);
     return;
    } catch (...) {}
    if (!settle(unpublished)) return;
    if (refused && !replace) {
     refuse(generation, std::string(common::types::exception_message(error, "Live analysis capacity unavailable", "Live allocation refused")));
     lane->output.reset();
     lane->input.reset();
     continue;
    }
    bool retire = false;
    {
     std::lock_guard lock(mutex_);
     if (!cancelled.stop_requested() && !replace_ && (replace || generation == generation_)) {
      retire = true;
      state_ = {LiveModelPhase::Failed, std::string(common::types::exception_message(error, "Live model failed", "Live model threw a nonstandard exception"))};
      paired_ = false;
      completed_ = {};
      pending_.reset();
     }
    }
    if (lane->output) lane->output->output.count.Reset();
    if (retire && !retire_provider()) return;
    changed_();
   }
   lane->output.reset();
   lane->input.reset();
  }
 } catch (...) {
  auto error = std::current_exception();
  {
   std::lock_guard lock(mutex_);
   state_ = {LiveModelPhase::Failed, std::string(common::types::exception_message(error, "Live model worker failed", "Live model worker threw a nonstandard exception"))};
  }
  changed_();
 }
 if (release->status() != cudaSuccess) {
  physical_failure(release->status());
  return;
 }
 if (!settle() || !retire_provider()) return;
 if (lane->stream) {
  const auto status = cudaStreamDestroy(lane->stream);
  if (status != cudaSuccess) physical_failure(status);
 }
}
}  // namespace mmltk::backend::media::live
