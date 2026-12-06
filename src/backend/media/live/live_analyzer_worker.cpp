#include "detail/live_analyzer_worker.h"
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
void LiveAnalyzerWorker::replace(LiveAnalysisProviderFactory factory, std::shared_ptr<LiveCudaReleaseStatus> release) {
 std::jthread finished;
 std::stop_source previous;
 {
  std::lock_guard replacement_lock(mutex_);
  if (!release || (release_ && release_ != release) || release->status() != cudaSuccess) return;
  release_ = release;
  if (worker_finished_) finished = std::move(worker_);
  previous = std::exchange(installation_, std::stop_source{});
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
 work_.notify_one();
 changed_();
 return true;
}
void LiveAnalyzerWorker::configure(bool enabled, LiveDisplaySettings display) {
 {
  std::lock_guard lock(mutex_);
  if (enabled_ == enabled && display_ == display) return;
  if (enabled_ != enabled) {
   ++generation_;
   if (performance_) performance_->reset_model();
   paired_ = false;
   completed_ = {};
   pending_ = enabled && state_.phase != LiveModelPhase::Failed ? latest_ : nullptr;
  }
  enabled_ = enabled;
  display_ = display;
  ++display_revision_;
 }
 work_.notify_one();
 changed_();
}
void LiveAnalyzerWorker::reset_input() {
 std::lock_guard lock(mutex_);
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
 work_.notify_one();
}
LiveModelState LiveAnalyzerWorker::state() const {
 std::lock_guard lock(mutex_);
 if (!enabled_) return {};
 auto result = state_;
 if (result.phase == LiveModelPhase::Ready) result.generation = generation_;
 return result;
}
bool LiveAnalyzerWorker::display(std::uint64_t generation, bool publish) {
 std::lock_guard lock(mutex_);
 if (!generation) return !paired_;
 if (!enabled_ || generation_ != generation || state_.phase != LiveModelPhase::Ready) return false;
 if (publish) paired_ = true;
 return true;
}
LiveAnalyzedInput LiveAnalyzerWorker::latest_completed() const {
 std::lock_guard lock(mutex_);
 auto input = completed_;
 input.display_revision = display_revision_;
 input.display = display_;
 return input;
}
void LiveAnalyzerWorker::cancel() {
 worker_.request_stop();
 std::stop_source install{std::nostopstate};
 {
  std::lock_guard lock(mutex_);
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
 auto settle = [&] {
  const auto status = lane->stream ? cudaStreamSynchronize(lane->stream) : cudaSuccess;
  if (status != cudaSuccess) physical_failure(status);
  return status == cudaSuccess;
 };
 auto retire_provider = [&] {
  if (lane->provider && !lane->provider->Shutdown()) {
   const auto status = static_cast<cudaError_t>(lane->provider->physical_status());
   physical_failure(status != cudaSuccess ? status : cudaErrorUnknown);
   return false;
  }
  lane->provider.reset();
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
  bool first_success = true;
  std::uint64_t installed{};
  for (;;) {
   LiveAnalysisProviderFactory factory;
   std::stop_token cancelled;
   std::uint64_t generation;
   bool replace;
   {
    std::unique_lock lock(mutex_);
    work_.wait(lock, stop, [&] { return replace_ || (pending_ && lane->provider); });
    if (stop.stop_requested() || release->status() != cudaSuccess) break;
    replace = std::exchange(replace_, false);
    if (replace)
     factory = std::move(factory_);
    else
     lane->input = std::move(pending_);
    cancelled = installation_.get_token();
    generation = generation_;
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
     {
      std::lock_guard lock(mutex_);
      if (!cancelled.stop_requested() && !replace_) {
       const auto capacity = lane->provider->capacity({0, 0, 1, 1});
       state_ = {LiveModelPhase::Ready, {}, capacity.mask_width != 0, capacity.joints != 0};
      }
     }
     changed_();
     continue;
    }
    auto& input = *lane->input;
    auto available = std::ranges::find_if(lane->pool, [](const auto& p) { return p.use_count() == 1; });
    if (available == lane->pool.end()) {
     if (lane->pool.size() == std::size_t(config_.analysis_slots) + config_.composite_slots + config_.retained_analysis_slots) {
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
     .source = {{input.pixels, input.pitch_bytes * input.height, {3, {input.height, input.width, 3}}, runtime::AnalysisElementType::Uint8}, input.pitch_bytes, input.width, input.height, 3, device},
     .source_ready = {device, reinterpret_cast<std::uintptr_t>(input.ready), reinterpret_cast<std::uintptr_t>(input.stream)},
     .regions = {&region, 1},
     .annotations = {&output, 1},
     .cancellation = cancelled
    };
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
    bool cold = false, published = false;
    if (terminal == runtime::AnalysisTerminal::Completed) {
     output.count.SetKnown(output.count.value(), output.value_capacity);
     cold = std::exchange(first_success, false);
     std::lock_guard lock(mutex_);
     if (performance_ && generation_ == generation && !replace_ && !cancelled.stop_requested() && !stop.stop_requested()) performance_->detected(input.produced_ns, started, ended);
     const bool newer_pending = pending_ && pending_->frame.session == input.frame.session && pending_->frame.sequence > input.frame.sequence;
     if (generation_ == generation && !replace_ && !cancelled.stop_requested() && !stop.stop_requested() && !(cold && newer_pending)) {
      completed_ = {lane->input, {lane->output, &output}, generation};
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
     log.trace(R"({{"event":"live.performance.detection","session":{},"frame":{},"produced_ns":{},"started_ns":{},"completed_ns":{},"terminal":{}}})", input.frame.session, input.frame.sequence,
      input.produced_ns, started, ended, std::to_underlying(terminal));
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
    try {
     std::rethrow_exception(error);
    } catch (const gpu::CudaError& failure) {
     if (failure.shared_failure()) {
      physical_failure(failure.status());
      return;
     }
    } catch (const runtime::CudaOperationError& failure) {
     const auto status = static_cast<cudaError_t>(failure.status());
     if (status != cudaErrorMemoryAllocation) {
      physical_failure(status);
      return;
     }
    } catch (const gpu::CudaContextFailure&) {
     physical_failure(cudaErrorUnknown);
     return;
    } catch (...) {}
    if (!settle()) return;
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
 if (!settle() || !retire_provider()) return;
 if (lane->stream) {
  const auto status = cudaStreamDestroy(lane->stream);
  if (status != cudaSuccess) physical_failure(status);
 }
}
}  // namespace mmltk::backend::media::live
