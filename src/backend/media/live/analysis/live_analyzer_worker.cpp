#include "live_analyzer_worker.h"
#include "live_session_controller.h"
#include "gpu/live_gpu_pipeline.h"
#include "timing/live_frame_pacer.h"
#include "gpu/live_gpu_publication.h"
#include "timing/live_performance.h"
#include "ingress/live_raw_frame_cache.h"
#include "samples/live_sample_collector.h"
#include "decision/live_class_routing.h"
#include "live_analysis_measurement.h"
#include "live_analysis_product.h"
#include "decision/live_decision_worker.h"
#include "backend/ml/runtime/analysis_activity.h"
#include "backend/ml/runtime/analysis_provider.h"
#include "backend/ml/runtime/analysis_storage.h"
#include "backend/ml/runtime/backend_factory.h"
#include "backend/ml/runtime/detector_execution.h"
#include "common/system/execution_policy.h"
#include "common/types/exception_message.h"
#include "frameworks/gpu/cuda/cuda_error.h"
#include "frameworks/gpu/cuda/cuda_context_scope.h"
#include "frameworks/gpu/cuda/cuda_high_water_allocation.h"
#include "frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include "common/system/time_utils.h"
#include <cuda_runtime_api.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <bitset>
#include <cstdlib>
#include <exception>
#include <new>
#include "frameworks/gpu/image/image_failure.h"
#include <iterator>
#include <limits>
#include <meta>
#include <mutex>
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
/// Supplies provider execution, cancellation and device annotation contracts to the analyzer.
namespace runtime = ml::runtime;

namespace {
/// Owns reusable device planes for one crop.
struct RegionStorage {
  /// Describes the crop and all reserved plane addresses for a provider.
  runtime::AnalysisAnnotationStorage output{};
  /// Retains the single allocation backing the region's output.
  LiveRetainedCudaStorage storage;
  /// Measures reusable device bytes including alignment gaps.
  std::size_t capacity{};

  /// Associate crop storage with its execution device and shared cleanup diagnostics.
  RegionStorage(int device, const std::shared_ptr<LiveCudaReleaseStatus>& release)
      : storage(device, release) {}

  /// Validate candidate, joint and mask limits, require crop-sized byte masks and grow an
  /// eight-byte-aligned plane allocation as needed.
  void prepare(runtime::AnalysisOutputCapacity limits, runtime::AnalysisRegion area) {
    if (limits.candidates > std::numeric_limits<std::int32_t>::max() ||
        limits.joints > data::catalog::kKeypointsPerClassCapacity ||
        bool(limits.mask_height) != bool(limits.mask_width) ||
        (limits.mask_width && limits.mask_type != runtime::AnalysisElementType::Uint8 &&
         limits.mask_type != runtime::AnalysisElementType::Float16 &&
         limits.mask_type != runtime::AnalysisElementType::Float32))
      throw std::invalid_argument("Live provider output capacity is invalid");
    output = {.source_region = area, .value_capacity = limits.candidates};
    output.keypoint_capacity = limits.joints;
    if (!limits.candidates)
      return;
    std::size_t total = 0;
    runtime::visit_analysis_planes(
        output, [&]<std::meta::info>(runtime::AnalysisPlaneRule rule,
                                     runtime::AnalysisDeviceBuffer& plane) {
          if (rule.head == runtime::AnalysisPlaneHead::Keypoints && !limits.joints)
            return;
          if (rule.head == runtime::AnalysisPlaneHead::Masks) {
            if (!limits.mask_width)
              return;
            if (limits.mask_type == runtime::AnalysisElementType::Uint8 &&
                (limits.mask_width != area.width || limits.mask_height != area.height))
              throw std::invalid_argument("Live byte masks require source resolution");
          }
          constexpr auto maximum = std::numeric_limits<std::size_t>::max();
          if (total > maximum - 7)
            throw std::length_error("Live analysis alignment exceeds addressable capacity");
          const auto offset = (total + 7U) & ~std::size_t{7};
          plane = rule.describe(limits, offset);
          if (!plane.capacity_bytes || plane.capacity_bytes > maximum - offset)
            throw std::length_error("Live analysis storage exceeds addressable capacity");
          total = offset + plane.capacity_bytes;
        });
    auto& allocation = storage.handles().allocation;
    if (total > capacity) {
      const auto result = allocation.ReplaceDeviceBytes(capacity, total);
      gpu::ensure_cuda_ok(result.failure, result.allocation_failed()
                                              ? "allocate Live analysis storage"
                                              : "replace Live analysis storage");
      if (auto* activity = runtime::AnalysisActivity::current)
        ++activity->result_allocations;
    }
    const auto base = reinterpret_cast<std::uintptr_t>(allocation.active());
    runtime::visit_analysis_planes(
        output,
        [&]<std::meta::info>(runtime::AnalysisPlaneRule, runtime::AnalysisDeviceBuffer& plane) {
          if (plane.capacity_bytes)
            plane.address += base;
        });
  }
};

/// Groups crop allocations and per-frame output descriptors for one result slot.
struct AnalysisStorage {
  /// Fixes the GPU for all newly allocated crop regions.
  const int device;
  /// Shares physical retirement failures across region owners.
  const std::shared_ptr<LiveCudaReleaseStatus> release;
  /// Retains reusable allocations by crop position across frames.
  std::vector<std::unique_ptr<RegionStorage>> regions;
  /// Exposes one writable descriptor per requested crop, including placeholders for missing
  /// providers.
  std::vector<runtime::AnalysisAnnotationStorage> output;
  /// Totals allocated bytes across crops with providers in the prepared frame.
  std::size_t capacity{};
  /// Identifies the configuration whose region capacities can be reused.
  std::uint64_t generation{};

  /// Bind a result slot to the specified device and release tracker.
  AnalysisStorage(int ordinal, const std::shared_ptr<LiveCudaReleaseStatus>& status)
      : device(ordinal), release(status) {}

  /// Match providers to equally ordered areas and refresh allocations for changed configurations or
  /// crop geometry.
  void prepare(std::span<const std::shared_ptr<runtime::AnalysisProvider>> providers,
               std::span<const runtime::AnalysisRegion> areas, std::uint64_t configuration) {
    while (regions.size() < areas.size())
      regions.push_back(std::make_unique<RegionStorage>(device, release));
    output.resize(areas.size());
    capacity = 0;
    for (std::size_t i = 0; i < areas.size(); ++i) {
      if (!providers[i]) {
        output[i] = {.source_region = areas[i]};
        continue;
      }
      if (generation != configuration || regions[i]->output.source_region != areas[i])
        regions[i]->prepare(providers[i]->capacity(areas[i]), areas[i]);
      output[i] = regions[i]->output;
      capacity += regions[i]->capacity;
    }
    generation = configuration;
  }
};

/// Keeps one model and its dependent crop execution contexts resident across route edits.
struct ResidentModel {
  /// Pairs a provider with the dedicated stream it borrows.
  struct Execution {
    /// Owns the nonblocking CUDA stream for this crop.
    cudaStream_t stream{};
    /// Retains the crop context until its stream settles and shutdown succeeds.
    std::shared_ptr<runtime::AnalysisProvider> provider;
    /// Identifies a provider installation for optional measurement only.
    std::uint64_t observed_generation{};
  };

  /// Preserves the immutable request and construction callback for reuse decisions.
  LiveAnalysisProvider factory;
  /// Stores the primary model first so dependent contexts can retire before it.
  std::vector<Execution> executions;
  /// Exposes preparation status, class meanings and available output heads.
  LiveModelSlotState state;

  /// Synchronize and retire excess contexts from the back, stopping on the first physical failure.
  cudaError_t Trim(std::size_t keep) noexcept {
    while (executions.size() > keep) {
      auto& execution = executions.back();
      if (execution.stream)
        if (const auto status = cudaStreamSynchronize(execution.stream); status != cudaSuccess)
          return status;
      if (execution.provider && !execution.provider->Shutdown()) {
        const auto status = static_cast<cudaError_t>(execution.provider->physical_status());
        return status == cudaSuccess ? cudaErrorUnknown : status;
      }
      execution.provider.reset();
      if (execution.stream)
        if (const auto status = cudaStreamDestroy(execution.stream); status != cudaSuccess)
          return status;
      executions.pop_back();
    }
    return cudaSuccess;
  }

  /// Prepare at least one execution, sharing the first model when possible and rejecting
  /// cancellation, provider failure or missing foreground definitions.
  void Prepare(std::size_t count, std::uint64_t& installations, std::stop_token stop) {
    while (executions.size() < count) {
      if (stop.stop_requested())
        throw std::runtime_error("Live model installation cancelled");
      auto& execution = executions.emplace_back();
      gpu::ensure_cuda_ok(cudaStreamCreateWithFlags(&execution.stream, cudaStreamNonBlocking),
                          "create Live crop inference stream");
      const runtime::BorrowedCommandStream stream{
        reinterpret_cast<std::uintptr_t>(execution.stream), true};
      if (executions.size() > 1)
        execution.provider = executions.front().provider->MakeLane(stream, stop);
      if (!execution.provider)
        execution.provider = factory.create(stream, stop);
      if (!execution.provider)
        throw std::runtime_error("Live analysis provider construction failed");
      gpu::ensure_cuda_ok(static_cast<cudaError_t>(execution.provider->physical_status()),
                          "prepare Live crop engine");
      if (performance::AnalysisMeasurement::configured())
        execution.observed_generation = ++installations;
    }
    const auto& first = *executions.front().provider;
    const auto catalog = first.catalog();
    if (catalog.domain == data::catalog::ClassReferenceDomain::Foreground && !catalog.catalog)
      throw std::invalid_argument("Live foreground model has no admitted catalog");
    const auto capacity = first.capacity({0, 0, 1, 1});
    state = {LiveModelPhase::Ready, {}, capacity.mask_width != 0, capacity.joints != 0, catalog};
  }
};

/// Holds the active inference pipeline, resident models and exact source and result leases.
struct AnalysisLane {
  /// Coordinates direct execution and eligible prearmed GPU dispatch.
  LiveGpuPipeline pipeline;
  /// Keeps a resident owner per selectable model slot.
  std::array<ResidentModel, kLiveModelSlots> models;
  /// Maps each crop to its execution provider or a null placeholder.
  std::inplace_vector<std::shared_ptr<runtime::AnalysisProvider>, runtime::kMaximumAnalysisRegions>
      providers;
  /// Associates measured crop positions with the installed provider generations.
  std::array<std::uint64_t, runtime::kMaximumAnalysisRegions> observed_generations{};
  /// Assigns diagnostic identities to newly prepared executions.
  std::uint64_t observed_installations{};
  /// Pairs crop providers with retained CUDA command streams in route order.
  std::inplace_vector<cudaStream_t, runtime::kMaximumAnalysisRegions> streams;
  /// Keeps source pixels alive through settlement of every issued crop.
  DeviceFrameLease input;
  /// Holds all writable outputs until they pass to the completed frame.
  std::shared_ptr<AnalysisStorage> output;
  /// Supplies the single or merged class meaning for the current assignment.
  runtime::AnalysisCatalog catalog;
  /// Pins immutable model and class assignments even when a provider later fails.
  std::shared_ptr<const LiveClassRouting> routing;

  /// Assign ready contexts in crop order, report unusable routes and fail the model state if no
  /// crop can run.
  void Bind(std::span<const LiveCropRoute> routes, LiveModelState& state) {
    const bool routed =
        std::ranges::any_of(
            routes, [](const auto& route) { return route.slot || !route.classes.empty(); }) ||
        std::ranges::any_of(std::span(models).subspan(1),
                            [](const auto& model) { return bool(model.factory.create); });
    routing = routed ? std::make_shared<const LiveClassRouting>(state.slots, routes) : nullptr;
    state.catalog = catalog = routing ? routing->catalog() : state.slots.front().catalog;
    providers.clear();
    streams.clear();
    std::array<std::size_t, kLiveModelSlots> next{};
    for (const auto& route : routes) {
      auto& slot = state.slots.at(route.slot);
      const auto index = providers.size();
      if (slot.phase != LiveModelPhase::Ready || (routing && !routing->Valid(index))) {
        providers.emplace_back();
        streams.emplace_back();
        if (slot.error.empty())
          slot.error =
              slot.phase == LiveModelPhase::Ready
                  ? "A requested crop class is unavailable or the model catalog is incompatible"
                  : "No model selected for this crop";
        continue;
      }
      const auto& execution = models[route.slot].executions.at(next[route.slot]++);
      providers.push_back(execution.provider);
      streams.push_back(execution.stream);
      observed_generations[index] = execution.observed_generation;
      state.has_masks |= slot.has_masks;
      state.has_keypoints |= slot.has_keypoints;
      state.phase = LiveModelPhase::Ready;
    }
    if (state.phase != LiveModelPhase::Ready) {
      state.phase = LiveModelPhase::Failed;
      for (const auto& slot : state.slots)
        if (!slot.error.empty()) {
          state.error = slot.error;
          break;
        }
    }
  }
};

/// Trace screen input and allocation size, reading three sample pixels only for explicitly probed
/// completed frames.
void observe_input(const DeviceFrameView& frame, runtime::AnalysisTerminal terminal,
                   std::uint64_t generation, std::size_t pool_size,
                   std::size_t output_bytes) noexcept {
  if (frame.capture.source != LiveSource::Screen)
    return;
  common::logging::observe("live", spdlog::level::trace, [&](auto& log) {
    const char* probe = std::getenv("MMLTK_RUN_WORKSPACE_WAYLAND_MODEL_PIXELS");
    log.trace(
        R"({{"event":"live.analysis.pool","session":{},"frame":{},"slots":{},"slot_bytes":{}}})",
        frame.frame.session, frame.frame.sequence, pool_size, output_bytes);
    if (!probe || std::string_view(probe) != "1" ||
        terminal != runtime::AnalysisTerminal::Completed) {
      log.trace(
          R"({{"event":"live.screen.model_input","session":{},"frame":{},"generation":{},"terminal":{}}})",
          frame.frame.session, frame.frame.sequence, generation, std::to_underlying(terminal));
      return;
    }
    const auto read = [&](unsigned x, unsigned y) {
      std::array<std::uint8_t, 3> bgr{};
      if (cudaMemcpy(bgr.data(),
                     reinterpret_cast<void*>(frame.pixels + y * frame.pitch_bytes + 3 * x), 3,
                     cudaMemcpyDeviceToHost) != cudaSuccess)
        return -1;
      if (frame.clean_order == frameworks::gpu::SourceChannels::Rgb)
        std::swap(bgr[0], bgr[2]);
      return (bgr[2] << 16) | (bgr[1] << 8) | bgr[0];
    };
    log.trace(
        R"({{"event":"live.screen.model_input","session":{},"frame":{},"generation":{},"terminal":{},"size":[{},{}],"rgb":[{},{},{}]}})",
        frame.frame.session, frame.frame.sequence, generation, std::to_underlying(terminal),
        frame.width, frame.height, read(0, 0), read(frame.width / 2, frame.height / 2),
        read(frame.width - 1, frame.height - 1));
  });
}
/// Distinguishes first-use admission conditions from subsequent inference.
enum class ForwardStartup : std::uint8_t {
  /// Allows a newer input to displace an unprimed first result.
  Cold,
  /// Marks the first result when all installed crop providers were already warmed.
  Primed,
  /// Applies after handing the initial result to decision processing.
  Steady
};

/// Groups installation identity and host timing for an inference attempt.
struct AnalysisTiming {
  /// Identifies the model generation installed at the last replacement.
  std::uint64_t installed{};
  /// Records the steady-clock submission start in nanoseconds.
  std::uint64_t started{};
  /// Records host-observed inference completion in steady-clock nanoseconds.
  std::uint64_t ended{};

  /// Trace the frame's logical outcome, device status, publication and decision timing when
  /// enabled.
  void observe(const DeviceFrameView& input, std::uint64_t generation,
               runtime::AnalysisTerminal terminal, runtime::RuntimeStatus physical,
               bool cold = false, bool published = false, std::uint64_t decided = 0) const {
    common::logging::observe("live", spdlog::level::trace, [&](auto& log) {
      if (started)
        log.trace(
            R"({{"event":"live.analysis.terminal","session":{},"frame":{},"generation":{},"installation":{},"terminal":{},"physical_status":{},"cold":{},"published":{},"started_ns":{},"ended_ns":{}}})",
            input.frame.session, input.frame.sequence, generation, installed,
            std::to_underlying(terminal), physical, cold, published, started, ended);
      log.trace(
          R"({{"event":"live.performance.detection","session":{},"frame":{},"produced_ns":{},"started_ns":{},"inference_completed_ns":{},"completed_ns":{},"terminal":{}}})",
          input.frame.session, input.frame.sequence, input.produced_ns, started, ended, decided,
          std::to_underlying(terminal));
    });
  }
};

/// Record crop geometry, provider versions, artifact and ranking evidence, marking incomplete or
/// mismatched measurements.
void observe_treatment(performance::AnalysisMeasurement::Window& window,
                       const DeviceFrameView& input, const AnalysisLane& lane,
                       std::uint64_t generation, std::uint64_t installed, bool detector,
                       std::uint64_t detector_end, std::uint64_t settled) noexcept {
  performance::AnalysisMeasurement::Treatment treatment{
    .capture = input.capture_identity,
    .session = input.arrival.session,
    .model = generation,
    .installation = installed,
    .geometry = input.capture.identity,
    .extent = input.capture.source_extent,
    .sampled = input.capture.sampled,
    .count = static_cast<std::uint32_t>(lane.output->output.size())};
  bool complete = detector_end && treatment.count == input.capture.crop_regions.size() &&
                  treatment.count <= treatment.crops.size();
  for (std::size_t i = 0; i < std::min<std::size_t>(treatment.count, treatment.crops.size()); ++i) {
    auto& crop = treatment.crops[i];
    const auto& annotation = lane.output->output[i];
    const auto& local = annotation.source_region;
    crop.source = {treatment.sampled.x + local.x, treatment.sampled.y + local.y, local.width,
                   local.height};
    crop.measure_detector = detector;
    crop.provider_generation = lane.observed_generations[i];
    complete &= crop.source.fits_within(treatment.extent) &&
                i < input.capture.crop_regions.size() &&
                crop.source == input.capture.crop_regions[i];
    if (!lane.providers[i]) {
      complete = false;
      continue;
    }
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

/// Separates recoverable capacity pressure from device failures requiring physical retirement.
struct AnalysisFailure {
  /// Marks a host or CUDA allocation refusal.
  bool capacity{};
  /// Carries the CUDA failure that prevents ordinary reuse or success when none was identified.
  cudaError_t physical = cudaSuccess;

  /// Inspect a nonempty exception for allocation refusal, shared CUDA failure or lost context.
  static AnalysisFailure Classify(const std::exception_ptr& error) noexcept {
    try {
      std::rethrow_exception(error);
    } catch (const std::bad_alloc&) {
      return {true};
    } catch (const gpu::CudaError& failure) {
      return {failure.status() == cudaErrorMemoryAllocation,
              failure.shared_failure() ? failure.status() : cudaSuccess};
    } catch (const runtime::CudaOperationError& failure) {
      const auto status = static_cast<cudaError_t>(failure.status());
      if (status == cudaErrorMemoryAllocation)
        return {true};
      return {false, status};
    } catch (const gpu::ImageStreamExecutionFailure& failure) {
      auto physical = runtime::runtime_physical_failure(failure.secondary());
      if (!physical)
        physical = runtime::runtime_physical_failure(failure.primary());
      return {false, physical ? static_cast<cudaError_t>(physical) : cudaErrorUnknown};
    } catch (const gpu::CudaContextFailure&) {
      return {false, cudaErrorUnknown};
    } catch (...) {
      return {};
    }
  }
};

/// Recompute mask and joint support from ready model slots still active.
void update_capabilities(LiveModelState& state, std::bitset<kLiveModelSlots> active) {
  state.has_masks = state.has_keypoints = false;
  for (std::size_t i = 0; i < kLiveModelSlots; ++i) {
    if (!active[i] || state.slots[i].phase != LiveModelPhase::Ready)
      continue;
    state.has_masks |= state.slots[i].has_masks;
    state.has_keypoints |= state.slots[i].has_keypoints;
  }
}

/// Fail preparing and ready slots together while retaining other slot outcomes.
void fail_models(LiveModelState& state, std::string error) {
  auto slots = std::move(state.slots);
  state = {LiveModelPhase::Failed, std::move(error)};
  for (auto& slot : slots)
    if (slot.phase == LiveModelPhase::Preparing || slot.phase == LiveModelPhase::Ready)
      slot = {LiveModelPhase::Failed, state.error};
  state.slots = std::move(slots);
}

/// Reads compact candidates and optional playback pixels on one stream without retaining sample
/// credits in terminal GPU custody.
class CompactReadback final {
  /// Keeps the exact resources of an unresolved read together.
  struct Transfer {
    /// Owns the nonblocking readback stream and blocking completion event.
    LiveRetainedCudaStorage storage;
    /// Retains source planes when physical completion cannot be proved.
    std::shared_ptr<const LiveDetectionCompletion> source;
    /// Keeps pinned destination pages valid during unresolved access.
    std::shared_ptr<LiveCandidateProduct> destination;
    /// Holds any concurrent playback copy until the same stream settles.
    std::shared_ptr<void> playback;

    /// Associate transfer resources with the selected GPU and release status.
    Transfer(int device, const std::shared_ptr<LiveCudaReleaseStatus>& release)
        : storage(device, release) {}
  };

  /// Preallocates terminal ownership for a failed stream wait.
  gpu::ReservedCudaRetirement retirement_;
  /// Borrows the worker's failure channel throughout readback operations.
  const std::shared_ptr<LiveCudaReleaseStatus>& release_;
  /// Owns stream resources until normal destruction or transfer to terminal custody.
  std::shared_ptr<Transfer> transfer_;

public:
  /// Create the readback stream and untimed completion event, propagating CUDA setup failures.
  CompactReadback(int device, const std::shared_ptr<LiveCudaReleaseStatus>& release)
      : release_(release), transfer_(std::make_shared<Transfer>(device, release)) {
    auto& h = transfer_->storage.handles();
    gpu::ensure_cuda_ok(cudaStreamCreateWithFlags(&h.stream, cudaStreamNonBlocking),
                        "create Live compact readback stream");
    gpu::ensure_cuda_ok(
        cudaEventCreateWithFlags(&h.event, cudaEventDisableTiming | cudaEventBlockingSync),
        "create Live compact readback event");
  }

  /// Submit candidate and optional playback copies, wait before publishing and retain all affected
  /// storage on failed settlement.
  [[nodiscard]] LiveCandidateProduct::Settlement Copy(
      const std::shared_ptr<LiveDetectionCompletion>& source,
      const std::shared_ptr<LiveCandidateProduct>& raw, LiveFramePacer* pacer) {
    const auto& h = transfer_->storage.handles();
    auto* window = performance::LiveMeasurement::active();
    auto* observation = performance::AnalysisMeasurement::at(window);
    const auto start = observation ? common::system::steady_clock_now_ns() : 0;
    auto [submitted, attempted] =
        raw->EnqueueDeviceCopy(reinterpret_cast<std::uintptr_t>(h.stream), nullptr,
                               observation ? &observation->readback : nullptr);
    const auto enqueued = observation ? common::system::steady_clock_now_ns() : 0;
    if (observation && enqueued >= start && enqueued < window->end_ns)
      observation->durations[performance::AnalysisDuration::readback_submission].add(enqueued -
                                                                                     start);
    if (pacer && submitted == cudaSuccess)
      submitted = pacer->Enqueue(*source, h.stream, transfer_->playback);
    if (attempted || transfer_->playback || submitted != cudaSuccess) {
      if (submitted == cudaSuccess)
        submitted = cudaEventRecord(h.event, h.stream);
      if (gpu::cuda_shared_failure(submitted))
        release_->record(submitted);
      const auto settled = submitted == cudaSuccess ? cudaEventSynchronize(h.event)
                                                    : cudaStreamSynchronize(h.stream);
      if (observation) {
        const auto finished = common::system::steady_clock_now_ns();
        if (settled != cudaSuccess || submitted != cudaSuccess)
          ++observation->readback_failures;
        if (settled == cudaSuccess && finished >= start && finished < window->end_ns)
          observation->durations[performance::AnalysisDuration::readback_physical_settlement].add(
              finished - start);
      }
      if (settled != cudaSuccess) {
        transfer_->source = source;
        transfer_->destination = raw;
        release_->record(settled);
        const auto first = release_->status();
        std::move(retirement_.lease)
            .Install(gpu::TerminalCudaCustody::Share(std::move(transfer_)), first);
        throw gpu::CudaError(first, "settle Live compact readback");
      }
      transfer_->playback.reset();
      if (submitted != cudaSuccess) {
        raw->SettleDeviceCopy();
        throw gpu::CudaError(submitted, "read completed Live candidates");
      }
    }
    return raw->CompleteDeviceCopy();
  }
};
}  // namespace

/// Manages separate bounded pools for device results and compact host candidates.
struct LiveAnalyzerWorker::ResultStorage {
  /// Caps the number of slots in each result pool.
  const std::size_t limit;
  /// Selects the CUDA ordinal for new device slots.
  const int device;
  /// Collects cleanup failures from pooled allocations.
  const std::shared_ptr<LiveCudaReleaseStatus> release;

  /// Derive pool limits from the capture configuration and retain device cleanup state.
  ResultStorage(const LiveDataPlaneConfig& config, int ordinal,
                const std::shared_ptr<LiveCudaReleaseStatus>& status)
      : limit(config.result_slot_count()), device(ordinal), release(status) {}

  /// Makes reusable result storage available to one frame at a time.
  template <class T>
  struct Slot {
    /// Keeps its allocation across successive frame borrows.
    T value;
    /// Publishes availability after the final reader releases the frame.
    std::atomic_bool idle{true};

    /// Construct the pooled value in place using the supplied storage arguments.
    explicit Slot(auto&&... args) : value(std::forward<decltype(args)>(args)...) {}
  };

  /// Borrow from the model thread with a new frame-specific control block so weak readers cannot
  /// follow reuse.
  template <class T>
  static std::shared_ptr<T> borrow(std::vector<std::shared_ptr<Slot<T>>>& slots, auto position,
                                   auto&&... args) {
    if (position == slots.end())
      position =
          slots.insert(position, std::make_shared<Slot<T>>(std::forward<decltype(args)>(args)...));

    /// Returns the slot on whichever thread drops the final frame reference.
    struct Read {
      /// Keeps the physical allocation alive even if its pool retires.
      std::shared_ptr<Slot<T>> slot;

      /// Release deferred masks before publishing the slot as idle to the model worker.
      ~Read() {
        if constexpr (std::is_same_v<T, LiveCandidateProduct>)
          slot->value.Reset();  // Release deferred masks before the device slot is sought again.
        slot->idle.store(true, std::memory_order_release);
      }
    };

    auto read = std::make_shared<Read>(*position);
    (*position)->idle.store(false, std::memory_order_relaxed);
    return {std::move(read), &(*position)->value};
  }

  /// Acquire the availability flag published by the last reader.
  static constexpr auto idle = [](const auto& slot) {
    return slot->idle.load(std::memory_order_acquire);
  };
  /// Retains the reusable crop allocation sets.
  std::vector<std::shared_ptr<Slot<AnalysisStorage>>> device_slots;
  /// Retains pinned candidate pages independently of device slot reuse.
  std::vector<std::shared_ptr<Slot<LiveCandidateProduct>>> compact_slots;

  /// Pairs both pool borrows required before inference can begin.
  struct Reservation {
    /// Reserves a device result for all crops in this frame.
    std::shared_ptr<AnalysisStorage> output;
    /// Reserves the pinned destination for subsequent compact reads.
    std::shared_ptr<LiveCandidateProduct> compact;
    /// Records the zero-based position of the borrowed device result.
    std::size_t slot{};
  };

  /// Borrow or grow both pools within their limits, returning an empty reservation if either is
  /// full.
  Reservation reserve() {
    const auto output = std::ranges::find_if(device_slots, idle);
    const auto compact = std::ranges::find_if(compact_slots, idle);
    if ((output == device_slots.end() && device_slots.size() >= limit) ||
        (compact == compact_slots.end() && compact_slots.size() >= limit))
      return {};
    const auto index = static_cast<std::size_t>(output - device_slots.begin());
    return {borrow(device_slots, output, device, release),
            borrow(compact_slots, compact, LiveCandidateProduct::Storage::Pinned), index};
  }

  /// Remove idle entries only when the pool holds the last physical reference.
  void retire_idle() {
    // A returning frame can publish availability before its physical slot reference is destroyed.
    const auto retired = [](const auto& slot) {
      return idle(slot) && slot.use_count() == 1;
    };
    std::erase_if(compact_slots, retired);
    std::erase_if(device_slots, retired);
  }
};

LiveAnalyzerWorker::LiveAnalyzerWorker(const LiveDataPlaneConfig& config,
                                       std::function<void()> changed, gpu::CudaDeviceOwner device,
                                       LivePerformanceTracker* performance)
    : config_(config), changed_(std::move(changed)), device_(device), performance_(performance) {
  auto initial = std::make_shared<std::vector<LiveCropRoute>>();
  for (const auto& placement : config.crop_placements)
    initial->push_back(placement.route);
  if (initial->empty())
    initial->emplace_back();
  routes_ = std::move(initial);
}

LiveAnalyzerWorker::~LiveAnalyzerWorker() {
  stop();
}

void LiveAnalyzerWorker::ResetPlayback() {
  ++playback_epoch_;
  playback_ = {};
}

void LiveAnalyzerWorker::StopAdmission() {
  // The stop-aware credit wait never takes the analyzer lock. A producer
  // already holding the subscription must still deliver its physical read.
  publication_.subscriber = nullptr;
  progress_->install(0);
  admission_.request_stop();
}

void LiveAnalyzerWorker::InvalidateAdmission() {
  ResetPlayback();
  StopAdmission();
  admission_ = std::stop_source{};
  ++generation_;
  if (performance_)
    performance_->reset_model();
  completed_ = {};
  paired_ = false;
}

void LiveAnalyzerWorker::InstallProgress(std::stop_token worker) {
  if (enabled_ && state_.phase == LiveModelPhase::Ready && worker.stop_possible() &&
      !worker.stop_requested())
    progress_->install(generation_);
}

void LiveAnalyzerWorker::ClearFailedModel() {
  progress_->install(0);
  pending_.reset();
  paired_ = false;
  ResetPlayback();
  completed_ = {};
}

bool LiveAnalyzerWorker::CompatibleDecisions(const LiveAnalyzedInput& input) const {
  return !input.decisions ||
         (input.decisions->request == policy_ && input.decisions->view == view_ &&
          input.decisions->tracking == display_.tracking);
}

void LiveAnalyzerWorker::replace(LiveAnalysisProviders providers,
                                 std::shared_ptr<LiveCudaReleaseStatus> release) {
  std::jthread finished;
  std::stop_source previous;
  {
    std::lock_guard replacement_lock(mutex_);
    if (!release || (release_ && release_ != release) || release->status() != cudaSuccess)
      return;
    release_ = release;
    if (worker_finished_)
      finished = std::move(worker_);
    previous = std::exchange(installation_, std::stop_source{});
    InvalidateAdmission();
    revalidate_ = false;
    providers_ = std::move(providers);
    state_ = {};
    for (std::size_t i = 0; i < providers_.size(); ++i)
      if (providers_[i].create)
        state_.phase = state_.slots[i].phase = LiveModelPhase::Preparing;
    const bool requested = state_.phase == LiveModelPhase::Preparing;
    pending_ = requested && enabled_ ? latest_ : nullptr;
    replace_ = true;
    if (!worker_.joinable() && requested) {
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
          } catch (...) {
            failure = std::current_exception();
          }
          std::lock_guard lock(mutex_);
          const auto physical = release->status();
          if (physical == cudaSuccess && !stop.stop_requested() && replace_ &&
              installing != installation_.get_token())
            continue;
          if (failure || physical != cudaSuccess) {
            ClearFailedModel();
            fail_models(state_, physical != cudaSuccess
                                    ? (failure ? std::string(common::types::exception_message(
                                                     failure, "Live model failed",
                                                     "Live model threw a nonstandard exception")) +
                                                     " / "
                                               : std::string{}) +
                                          gpu::CudaError(physical, "Live model worker").what()
                                    : std::string(common::types::exception_message(
                                          failure, "Live model worker failed",
                                          "Live model worker threw a nonstandard exception")));
            providers_ = {};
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
    if (generation != generation_ || state_.phase != LiveModelPhase::Ready)
      return false;
    cancelled = installation_;
    InvalidateAdmission();
    fail_models(state_, std::move(error));
    pending_.reset();
    providers_ = {};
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
    if (generation != generation_ || state_.error == detail)
      return;
    state_.error = std::move(detail);
  }
  changed_();
}

void LiveAnalyzerWorker::configure_policy(std::shared_ptr<const LivePolicyRead> next,
                                          LiveViewRequest view) {
  if (!next)
    throw std::invalid_argument("Live decision policy is absent");
  {
    std::lock_guard lock(mutex_);
    if ((policy_ == next || *policy_ == *next) && view_ == view)
      return;
    ResetPlayback();
    policy_ = std::move(next);
    view_ = std::move(view);
    revisit_ = true;
  }
  work_.notify_all();
}

void LiveAnalyzerWorker::configure(bool enabled, LiveDisplaySettings display, bool following) {
  {
    std::lock_guard lock(mutex_);
    if (enabled_ == enabled && display_ == display && following_ == following)
      return;
    const bool display_changed = enabled_ != enabled || display_ != display;
    const bool changing_playback = following_ != following && enabled_ &&
                                   display_.tracking.paced() && !config_.capture.qualification;
    if (following_ != following) {
      following_ = following;
      // A consumed image is not a new analysis. Withdraw any older paced
      // submission, including work already on the compositing stream.
      awaiting_analysis_ = changing_playback && !following;
      if (changing_playback) {
        ResetPlayback();
        ++display_revision_;
        work_.notify_all();
      }
      if (!display_changed)
        return;
    }
    auto compatible = display_.tracking;
    compatible.history_frames = display.tracking.history_frames;
    const bool keep_playback = following && display_.tracking.paced() && display.tracking.paced() &&
                               compatible == display.tracking &&
                               display.confidence == display_.confidence;
    if (!keep_playback && !changing_playback && enabled_ == enabled)
      ResetPlayback();
    if (enabled_ != enabled) {
      InvalidateAdmission();
      state_.dispatch = {};
      revalidate_ = enabled && state_.phase == LiveModelPhase::Ready;
      pending_ = enabled && state_.phase != LiveModelPhase::Failed ? latest_ : nullptr;
    }
    if (display.confidence != display_.confidence &&
        display.confidence != policy_->inherited_confidence) {
      auto next = std::make_shared<LivePolicyRead>(*policy_);
      next->inherited_confidence = display.confidence;
      policy_ = std::move(next);
      revisit_ = true;
    }
    enabled_ = enabled;
    InstallProgress(worker_.get_stop_token());
    revisit_ |= !keep_playback && display.tracking != display_.tracking;
    display_ = display;
    ++display_revision_;
  }
  work_.notify_all();
  changed_();
}

void LiveAnalyzerWorker::reset_input() {
  std::lock_guard lock(mutex_);
  InvalidateAdmission();
  InstallProgress(worker_.get_stop_token());
  state_.dispatch = {};
  latest_.reset();
  pending_.reset();
  work_.notify_all();
}

void LiveAnalyzerWorker::configure_regions(std::span<const VisualRegion> regions,
                                           VisualRegion bounds,
                                           std::span<const LiveCropRoute> routes) {
  if (!valid_crop_routes(routes, regions.size()))
    throw std::invalid_argument("Invalid Live crop routing");
  auto next = std::make_shared<std::vector<LiveCropRoute>>(routes.begin(), routes.end());
  if (next->empty())
    next->resize(std::max(std::size_t{1}, regions.size()));
  std::lock_guard lock(mutex_);
  regions_.clear();
  for (const auto& region : regions)
    regions_.push_back({region.x - bounds.x, region.y - bounds.y, region.width, region.height});
  if (*routes_ != *next) {
    routes_ = std::move(next);
    rebind_ = true;
    if (state_.phase == LiveModelPhase::Failed &&
        std::ranges::any_of(state_.slots,
                            [](const auto& slot) { return slot.phase == LiveModelPhase::Ready; })) {
      state_.phase = LiveModelPhase::Preparing;
      state_.error.clear();
    }
    work_.notify_all();
  }
}

void LiveAnalyzerWorker::arrived(capture::SourceArrival arrival) {
  progress_->arrived(arrival);
}

void LiveAnalyzerWorker::offer(DeviceFrameLease frame) {
  LiveGpuPipeline* subscriber{};
  DeviceFrameLease replaced;
  {
    std::lock_guard lock(mutex_);
    if (release_ && release_->status() != cudaSuccess)
      return;
    subscriber = std::exchange(publication_.subscriber, nullptr);
    if (subscriber) {
      // The GPU must also settle incompatible and pre-arm publications.
      // Holding this read obliges the worker to wait through withdrawal.
      if (progress_->latest().admits(frame->arrival))
        latest_ = frame;
      // A refused independent read reaches SourceReady as an uncharged source,
      // which cancels the reserved GPU admission without reading its pixels.
      if (auto retained = LiveRawFrameCache::retain(frame))
        frame = std::move(retained);
      publication_.input = frame;
      publication_.start = common::system::steady_clock_now_ns();
    } else {
      if (!progress_->latest().admits(frame->arrival) ||
          (latest_ && latest_->arrival.session == frame->arrival.session &&
           latest_->arrival.ordinal > frame->arrival.ordinal)) {
        performance::SourceMeasurement::record(frame->arrival,
                                               performance::SourceDisposition::StalePending);
        return;
      }
      latest_ = frame;
      if (!enabled_ || state_.phase == LiveModelPhase::Disabled ||
          state_.phase == LiveModelPhase::Failed) {
        performance::SourceMeasurement::record(frame->arrival,
                                               performance::SourceDisposition::Disabled);
        return;
      }
      if (pending_ && performance_)
        performance_->model_dropped();
      replaced = std::exchange(pending_, std::move(frame));
    }
  }
  if (subscriber) {
    std::exception_ptr failure;
    try {
      subscriber->SourceReady(frame);
    } catch (...) {
      failure = std::current_exception();
    }
    std::lock_guard lock(mutex_);
    publication_.error = std::move(failure);
    publication_.delivered = true;
  }
  work_.notify_all();
  if (replaced)
    performance::SourceMeasurement::record(replaced->arrival,
                                           performance::SourceDisposition::PendingReplaced);
  if (replaced)
    common::logging::observe("live", spdlog::level::trace, [&](auto& log) {
      const auto id = replaced->frame;
      replaced.reset();
      auto* window = performance::AnalysisMeasurement::at(performance::LiveMeasurement::active());
      const auto start = window ? common::system::steady_clock_now_ns() : 0;
      log.trace(R"({{"event":"live.analysis.replaced","session":{},"frame":{}}})", id.session,
                id.sequence);
      if (window)
        window->durations[performance::AnalysisDuration::diagnostic_delivery].add(
            common::system::steady_clock_now_ns() - start);
    });
}

LiveModelState LiveAnalyzerWorker::state() const {
  std::lock_guard lock(mutex_);
  if (!enabled_)
    return {};
  auto result = state_;
  result.progress = progress_;
  if (result.phase == LiveModelPhase::Ready)
    result.generation = generation_;
  return result;
}

bool LiveAnalyzerWorker::display(const LiveAnalyzedInput& input, bool publish) {
  std::lock_guard lock(mutex_);
  if (input.completion && (!input.HasFinalDecisions() ||
                           !progress_->latest().admits(input.source()->arrival, input.pacing)))
    return false;
  if (!input.generation())
    return !paired_;
  if (input.display_revision != display_revision_ || !CompatibleDecisions(input))
    return false;
  if (!enabled_ || generation_ != input.generation() || state_.phase != LiveModelPhase::Ready)
    return false;
  if (publish)
    paired_ = true;
  return true;
}

LiveAnalyzedInput LiveAnalyzerWorker::latest_completed() const {
  std::lock_guard lock(mutex_);
  if (awaiting_analysis_)
    return {};
  auto input = playback_.completion ? playback_ : completed_;
  if (input.source() && !progress_->latest().admits(input.source()->arrival, input.pacing))
    return {};
  if (!CompatibleDecisions(input))
    return {};
  input.display_revision = display_revision_;
  input.display = display_;
  return input;
}

void LiveAnalyzerWorker::cancel() {
  worker_.request_stop();
  std::stop_source install{std::nostopstate};
  {
    std::lock_guard lock(mutex_);
    StopAdmission();
    install = installation_;
  }
  install.request_stop();
  work_.notify_all();
}

void LiveAnalyzerWorker::stop() {
  cancel();
  if (worker_.joinable())
    worker_.join();
  reset_input();
  std::unique_ptr<ResultStorage> retired;
  std::lock_guard lock(mutex_);
  progress_->install(0);
  progress_->arrived({});
  retired = std::move(results_);
  state_ = {};
  release_.reset();
  replace_ = rebind_ = revalidate_ = false;
  providers_ = {};
}

/// Hands one completed forward to decision processing while leaving provider retirement on the
/// inference thread.
struct LiveAnalyzerWorker::DecisionQueue {
  /// Maps delayed class or joint failures back to their owning model slots.
  using Failures = LiveCandidateProduct::SlotFailures;
  /// Passes rejection reasons to the provider thread for retirement after outstanding work settles.
  Failures failed{};
  /// Associates pending slot failures with the generation that produced them.
  std::uint64_t generation{};

  /// Carries an exact completed source through its first policy and sampling pass.
  struct Initial {
    /// Retains source pixels, annotations and model identity for the completed inference.
    std::shared_ptr<LiveDetectionCompletion> completion;
    /// Owns the pinned destination used to construct immutable candidates.
    std::shared_ptr<LiveCandidateProduct> raw;
    /// Reserves sample collector capacity independently of the GPU transfer resources.
    LiveSampleCollector::Credit credit;
    /// Signals replacement or withdrawal of this result's provider installation.
    std::stop_token installation;
    /// Preserves original inference timestamps through asynchronous decisions.
    AnalysisTiming timing;
    /// Selects first-frame admission rules when a newer input has arrived.
    ForwardStartup startup;
    /// Borrows the completion's descriptor array until readback and route validation finish.
    std::span<runtime::AnalysisAnnotationStorage> output;
    /// Tracks surviving model slots as crop failures are discovered.
    std::bitset<kLiveModelSlots> active;
    /// Retains the submitted generation's crop-to-model assignments.
    std::shared_ptr<const LiveClassRouting> routing;
    /// Collects per-slot failures from settling this candidate set.
    Failures failed{};

    /// Read and attach candidates, disable rejected routed slots and detach paced storage,
    /// returning catalog refusal or throwing if all slots fail.
    [[nodiscard]] std::string_view ReadCandidates(CompactReadback& readback, int device,
                                                  LiveFramePacer* pacer) {
      const auto& input = *completion->pixels_;
      raw->PrepareDevice(input.frame, input.width, input.height, output,
                         {completion->annotations_, device},
                         {completion->catalog(), std::move(routing), active});
      const auto settled = readback.Copy(completion, raw, pacer);
      failed = settled.failed;
      if (completion->provenance()) {
        const char* failure{};
        for (std::size_t i = 0; i < output.size(); ++i) {
          const auto& region = raw->regions()[i];
          if (region.executed)
            continue;
          output[i] = {.source_region = output[i].source_region};
          completion->incomplete_ = true;
          if (failed[region.model_slot]) {
            active.reset(region.model_slot);
            failure = failed[region.model_slot];
          }
        }
        if (failure && active.none())
          throw std::invalid_argument(failure);
      }
      completion->candidates_ = raw;
      if (settled.refusal)
        return settled.refusal;
      output = {};
      if (pacer)
        pacer->Detach(*completion, *raw);
      return {};
    }
  };

  /// Holds the pending decision until consumed, preventing a third overlapping forward.
  std::optional<Initial> initial;
  /// Signals that the decision worker is prepared to accept results.
  bool ready{};
  /// Returns an uncaught decision exception to the provider thread.
  std::exception_ptr failure;
};

void LiveAnalyzerWorker::evaluate_decisions(DecisionQueue& queue, std::stop_token finish,
                                            std::stop_token run_stop,
                                            const std::shared_ptr<LiveCudaReleaseStatus>& release) {
  const auto& placement = config_.capture.execution->placement;
  try {
    common::system::ScopedExecutionPolicy placement_policy(
        {{config_.decision_cpu}, "live-decision", 0, placement.numa_node, -10, false});
    common::system::LockedWorkerStack stack(placement.numa_node);
    common::logging::observe("live", spdlog::level::trace, [&](auto& log) {
      log.trace(
          R"({{"event":"live.decision.placement","cpu":{},"numa_node":{},"locked_stack_bytes":{}}})",
          config_.decision_cpu, placement.numa_node, stack.bytes());
    });
    gpu::ResourceOwnerCommandAuthority decision_commands(config_.resource_worker);
    LivePhysicalCudaContext physical(decision_commands.binding(), device_, config_.device_api,
                                     release);
    auto context = physical.scope();
    if (!context)
      throw std::runtime_error("Live decision context unavailable");
    CompactReadback readback(device_.device, release);
    std::unique_ptr<LiveFramePacer> pacer;
    std::uint64_t epoch{};
    LiveDecisionWorker evaluator(device_.device, *config_.capture.execution, release);
    {
      std::lock_guard lock(mutex_);
      queue.ready = true;
    }
    work_.notify_all();
    for (;;) {
      LiveAnalyzedInput frame;
      DecisionQueue::Initial* initial{};
      bool pace{};
      std::shared_ptr<const LivePolicyRead> policy;
      LiveViewRequest view;
      {
        std::unique_lock lock(mutex_);
        work_.wait(lock, finish, [&] {
          return epoch != playback_epoch_ || queue.initial || (revisit_ && completed_.source()) ||
                 release->status() != cudaSuccess;
        });
        gpu::ensure_cuda_ok(release->status(), "enter Live decision readback");
        if (epoch != playback_epoch_) {
          epoch = playback_epoch_;
          lock.unlock();
          if (pacer) {
            pacer.reset();
            evaluator.TrimAssist(true);
          }
          continue;
        }
        if (queue.initial) {
          pace =
              following_ && enabled_ && display_.tracking.paced() && !config_.capture.qualification;
          initial = &*queue.initial;
          frame.completion = initial->completion;
        } else {
          if (finish.stop_requested())
            return;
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
          if (pace && !pacer)
            pacer.reset(new (std::nothrow)
                            LiveFramePacer(config_.result_slot_count(), config_.playback_bytes));
          if (pace && pacer) {
            if (pacer->TrimRequested())
              evaluator.TrimAssist();
            pacer->AssistStorage(evaluator.AssistBytes());
          }
          refusal = initial->ReadCandidates(readback, device_.device, pace ? pacer.get() : nullptr);
        } catch (const std::bad_alloc&) {
          refusal = "Live compact decision storage is unavailable";
        } catch (const std::length_error& error) {
          refusal = error.what();
        } catch (const gpu::CudaError& error) {
          if (error.shared_failure() || release->status() != cudaSuccess)
            throw;
          refusal = error.what();
          invalid_output = error.status() != cudaErrorMemoryAllocation;
        } catch (const std::invalid_argument& error) {
          refusal = error.what();
          invalid_output = true;
        }
        gpu::ensure_cuda_ok(release->status(), "complete Live compact readback");
        if (!completion.candidates_)
          initial->raw->Reset();
        std::lock_guard lock(mutex_);
        if (frame.generation() == generation_ && state_.phase == LiveModelPhase::Ready &&
            !invalid_output &&
            std::ranges::any_of(initial->failed, [](auto reason) { return reason != nullptr; })) {
          queue.generation = generation_;
          queue.failed = initial->failed;
          for (std::size_t id = 0; id < kLiveModelSlots; ++id) {
            auto& model = state_.slots[id];
            if (initial->failed[id]) {
              model.phase = LiveModelPhase::Failed;
              model.error = initial->failed[id];
            }
          }
          update_capabilities(state_, initial->active);
          work_.notify_all();
        }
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
          if (initial)
            cancel =
                config_.samples && config_.samples->active() ? run_stop : initial->installation;
          evaluator.Evaluate(frame, policy, cancel, view, nullptr, pace ? pacer.get() : nullptr);
        } catch (const gpu::ImageStreamExecutionFailure&) {
          throw;
        } catch (const gpu::CudaContextFailure&) {
          throw;
        } catch (const gpu::CudaError& error) {
          if (error.shared_failure())
            throw;
          refusal = error.what();
        } catch (const std::exception& error) {
          refusal = error.what();
        }
      }
      gpu::ensure_cuda_ok(release->status(), "complete Live decision");
      if (pace && pacer && !frame.HasFinalDecisions()) {
        // A refused mask edit never reaches Select. Release optional retention
        // now so the next ordinary decision can reclaim its capacity.
        pacer->Pressure();
        evaluator.TrimAssist();
      }
      const auto decided = initial && frame.decisions ? common::system::steady_clock_now_ns() : 0;
      if (decision_sample && decided >= decision_start && decided < decision_window->end_ns &&
          initial->timing.started >= decision_window->begin_ns &&
          initial->timing.started < decision_window->end_ns) {
        const auto& completed = *initial->completion;
        decision_sample->decisions.add(
            {{{completed.arrival(), completed.generation(), completed.detector().end_ns},
              initial->timing.ended},
             decided - decision_start});
      }
      // Called under the analyzer lock only for an initial decision.
      const auto current = [&] {
        return frame.generation() == generation_ && state_.phase == LiveModelPhase::Ready &&
               !replace_ && !initial->installation.stop_requested() && !run_stop.stop_requested();
      };
      {
        std::lock_guard lock(mutex_);
        if (frame.generation() == generation_ && (materialization_refused || policy == policy_) &&
            state_.phase == LiveModelPhase::Ready && !invalid_output)
          state_.error =
              !refusal.empty() || !frame.decisions ? refusal : frame.decisions->assist_failure;
        if (!initial && refusal.empty() && frame.HasFinalDecisions() && policy == policy_ &&
            view == view_ && completed_.completion == frame.completion) {
          completed_ = std::move(frame);
          awaiting_analysis_ = false;
          playback_ = {};
          ++display_revision_;
        }
        if (initial && decided && performance_ && current())
          performance_->detected(frame.source()->produced_ns, decided);
      }
      if (initial) {
        auto& completion = *initial->completion;
        completion.initial_ = frame.decisions;
        completion.refusal_ = std::move(refusal);
        common::logging::observe("live", spdlog::level::trace, [&](auto& log) {
          const auto* decision = completion.initial_.get();
          const auto& geometry = completion.capture();
          const auto matching =
              std::ranges::count_if(policy->policy.regions, [&](const auto& region) {
                return region.enabled && region.binding.matches(spatial_binding(geometry));
              });
          log.trace(
              R"({{"event":"live.collection.decision","session":{},"frame":{},"model":{},"policy":{},"regions":{},"matching_regions":{},"candidates":{},"background":{},"qualifying":{},"credit":{},"active":{},"refused":{},"refinement_complete":{}}})",
              completion.frame().session, completion.frame().sequence, completion.generation(),
              policy->edit_revision, policy->policy.regions.size(), matching,
              decision ? decision->candidates.size() : 0,
              decision ? std::ranges::count(decision->candidates, true, &LiveDecision::background)
                       : 0,
              decision ? std::ranges::count(decision->candidates, true, &LiveDecision::collect) : 0,
              bool(initial->credit), config_.samples && config_.samples->active(),
              !completion.refusal_.empty(), decision && decision->refinement_complete);
          if (!decision || policy->policy.regions.empty())
            return;
          const auto candidate = std::ranges::find_if(
              decision->candidates, [](const auto& value) { return value.raw >= value.threshold; });
          if (candidate == decision->candidates.end())
            return;
          const auto& region = completion.candidates()->regions()[candidate->region];
          const auto& box = region.Proposal(candidate->candidate);
          log.trace(
              R"({{"event":"live.collection.proposal","session":{},"frame":{},"region":{},"candidate":{},"proposal":[{},{},{},{}],"source_offset":[{},{}]}})",
              completion.frame().session, completion.frame().sequence, candidate->region,
              candidate->candidate, box[0], box[1], box[2], box[3],
              geometry.sampled.x + region.source_region.x,
              geometry.sampled.y + region.source_region.y);
        });
        if (initial->credit)
          std::move(initial->credit).Complete(initial->completion);
        if (invalid_output) {
          (void)reject(frame.generation(), completion.refusal_);
        } else if (!run_stop.stop_requested() && !initial->installation.stop_requested() &&
                   config_.detection_completed) {
          try {
            config_.detection_completed(initial->completion);
          } catch (...) {
            auto error = std::current_exception();
            const auto failure = AnalysisFailure::Classify(error);
            if (failure.physical != cudaSuccess)
              throw;
            auto detail = std::string(common::types::exception_message(
                error, "Live model failed", "Live model threw a nonstandard exception"));
            if (failure.capacity)
              refuse(frame.generation(), std::move(detail));
            else
              (void)reject(frame.generation(), std::move(detail));
            frame.decisions.reset();
          }
        }
        const auto timing = initial->timing;
        const auto startup = initial->startup;
        auto observed = initial->completion;
        bool published = false;
        LiveAnalyzedInput playback;
        {
          std::unique_lock lock(mutex_);
          const auto id = completion.frame();
          const bool newer = latest_ && latest_->frame.session == id.session &&
                             latest_->frame.sequence > id.sequence;
          // Admission is always against the actual unadjusted source. Consume
          // provider credit before selection and do all history work unlocked.
          const bool admitted = frame.HasFinalDecisions() && current() &&
                                progress_->latest().admits(completion.arrival()) &&
                                !(startup == ForwardStartup::Cold && newer);
          const bool selecting =
              admitted && pace && epoch == playback_epoch_ && policy == policy_ && view == view_;
          if (selecting)
            frame.display = display_;
          queue.initial.reset();
          if (selecting) {
            lock.unlock();
            work_.notify_all();
            try {
              if (pacer)
                playback = pacer->Select(frame, decided, evaluator.AssistBytes(true));
            } catch (const std::bad_alloc&) {
              pacer.reset();
              evaluator.TrimAssist();
            }
            if (!pacer) {
              playback = frame;
              playback.pacing = {.requested_frames = frame.display.tracking.history_frames,
                                 .limited = true};
            }
            if (playback.source())
              common::logging::observe("live", spdlog::level::trace, [&](auto& log) {
                const auto& delay = playback.pacing;
                log.trace(
                    R"({{"event":"live.playback.selected","session":{},"model":{},"newest":{},"selected":{},"intervals":{},"requested":{},"source_frames":{},"delay_ms":{},"limited":{}}})",
                    completion.frame().session, completion.generation(),
                    completion.arrival().ordinal, playback.source()->arrival.ordinal, delay.frames,
                    delay.requested_frames, delay.source_frames, delay.delay_ms, delay.limited);
              });
            lock.lock();
          }
          if (admitted && !(pace && awaiting_analysis_) && frame.generation() == generation_ &&
              state_.phase == LiveModelPhase::Ready && !replace_ && !run_stop.stop_requested() &&
              (!selecting || progress_->latest().admits(completion.arrival()))) {
            awaiting_analysis_ = false;
            revisit_ = policy != policy_ || view != view_ ||
                       (frame.display.tracking != display_.tracking && epoch != playback_epoch_);
            completed_ = std::move(frame);
            if (!selecting || epoch != playback_epoch_)
              playback_ = {};
            else if (playback.source())
              playback_ = std::move(playback);
            published = true;
          }
        }
        work_.notify_all();
        changed_();
        timing.observe(*observed->pixels_, observed->generation(),
                       runtime::AnalysisTerminal::Completed, runtime::kRuntimeSuccess,
                       startup != ForwardStartup::Steady, published, decided);
        continue;
      }
      changed_();
    }
  } catch (...) {
    auto error = std::current_exception();
    const auto failure = AnalysisFailure::Classify(error);
    if (failure.physical != cudaSuccess)
      release->record(failure.physical);
    std::stop_source cancel{std::nostopstate};
    {
      std::lock_guard lock(mutex_);
      queue.failure = error;
      queue.initial.reset();
      // A queued replacement already stopped the old wait and installed a fresh
      // admission source. A waiter on this worker exists only after consumption.
      if (!replace_) {
        StopAdmission();
        cancel = installation_;
      }
    }
    cancel.request_stop();
    work_.notify_all();
    changed_();
  }
}

void LiveAnalyzerWorker::run(std::stop_token stop,
                             const std::shared_ptr<LiveCudaReleaseStatus>& release) {
  if (stop.stop_requested() || release->status() != cudaSuccess)
    return;
  if (!results_)
    results_ = std::make_unique<ResultStorage>(config_, device_.device, release);
  auto lane = std::make_shared<AnalysisLane>();
  gpu::ReservedCudaRetirement retirement;
  const int device = device_.device;
  gpu::ResourceOwnerCommandAuthority commands(config_.resource_worker);
  LivePhysicalCudaContext cuda(commands.binding(), device_, config_.device_api, release);
  auto scope = cuda.scope();
  if (!scope)
    throw gpu::CudaError(scope.status(), "enter Live model worker context");
  auto physical_failure = [&](cudaError_t status) {
    progress_->install(0);
    std::move(retirement.lease).Install(gpu::TerminalCudaCustody::Share(std::move(lane)), status);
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
  auto trim = [&](ResidentModel& model, std::size_t keep) {
    const auto status = model.Trim(keep);
    if (status == cudaSuccess)
      return true;
    physical_failure(status);
    return false;
  };
  auto clear_pipeline = [&] {
    if (const auto status = lane->pipeline.Close(); status != cudaSuccess) {
      physical_failure(status);
      return false;
    }
    lane->providers.clear();
    lane->streams.clear();
    lane->routing.reset();
    lane->output.reset();
    return true;
  };
  auto retire_provider = [&] {
    if (!clear_pipeline())
      return false;
    for (auto& model : lane->models) {
      if (!trim(model, 0))
        return false;
      model = {};
    }
    results_->retire_idle();
    return true;
  };
  std::exception_ptr worker_failure;
  try {
    const auto& placement = config_.capture.execution->placement;
    common::system::ScopedExecutionPolicy policy(
        common::system::ExecutionPolicyRequest::compute_group(placement, "live-analysis"));
    const auto origin = std::make_shared<const LiveAnalysisOrigin>(
        device, *config_.capture.execution, release, config_.policies);
    DecisionQueue decisions;
    std::jthread decision_thread(
        [&](std::stop_token finish) { evaluate_decisions(decisions, finish, stop, release); });
    auto startup = ForwardStartup::Cold;
    std::uint64_t installed{};
    decltype(regions_) regions;
    std::vector<runtime::AnalysisResult> submissions;
    bool prepare_next = false;
    const auto active_slots = [&] {
      std::bitset<kLiveModelSlots> active;
      for (std::size_t i = 0; i < lane->providers.size(); ++i)
        if (lane->providers[i])
          active.set(lane->routing ? lane->routing->assignment(i).slot : 0);
      return active;
    };
    // Only call after every issued read has settled. The original routing
    // stays attached to this generation even after one model retires.
    const auto exclude = [&](std::size_t crop, std::string cause, std::uint64_t generation) {
      if (const auto status = lane->pipeline.Close(); status != cudaSuccess) {
        physical_failure(status);
        return false;
      }
      const auto id = lane->routing->assignment(crop).slot;
      auto& model = lane->models[id];
      for (std::size_t j = 0; j < lane->providers.size(); ++j)
        if (lane->routing->assignment(j).slot == id) {
          lane->providers[j].reset();
          lane->streams[j] = nullptr;
          if (lane->output)
            lane->output->output[j] = {.source_region = lane->output->output[j].source_region};
        }
      if (!trim(model, 0))
        return false;
      model.state.phase = LiveModelPhase::Failed;
      model.state.error = std::move(cause);
      std::lock_guard lock(mutex_);
      if (!replace_ && generation_ == generation) {
        state_.slots[id] = model.state;
        update_capabilities(state_, active_slots());
      }
      return true;
    };
    const auto retire_invalid = [&](std::unique_lock<std::mutex>& lock) {
      const auto failed = std::exchange(decisions.failed, {});
      const auto generation = std::exchange(decisions.generation, 0);
      lock.unlock();
      prepare_next = false;
      for (std::size_t i = 0; i < lane->providers.size(); ++i) {
        const auto cause = failed[lane->routing->assignment(i).slot];
        if (cause && lane->providers[i] && !exclude(i, cause, generation))
          return false;
      }
      lock.lock();
      return true;
    };
    for (;;) {
      LiveAnalysisProviders factories;
      decltype(routes_) routes;
      LiveSampleCollector::Credit credit;
      std::stop_token cancelled;
      std::uint64_t generation;
      bool replace, rebind, revalidate, await_source = false;
      performance::GpuMeasurement::Admission resources;
      std::optional<runtime::AnalysisActivity::Scope> observation;
      {
        std::unique_lock lock(mutex_);
        const auto active = [&] {
          return pending_ ||
                 (prepare_next && latest_ && enabled_ && state_.phase == LiveModelPhase::Ready);
        };
        work_.wait(lock, stop, [&] {
          return decisions.failure || decisions.generation || replace_ || rebind_ || revalidate_ ||
                 (decisions.ready && state_.phase == LiveModelPhase::Ready && active()) ||
                 release->status() != cudaSuccess;
        });
        if (stop.stop_requested() || release->status() != cudaSuccess)
          break;
        if (decisions.failure)
          std::rethrow_exception(decisions.failure);
        if (decisions.generation) {
          if (!retire_invalid(lock))
            return;
          continue;
        }
        if (performance::GpuMeasurement::at(performance::LiveMeasurement::active())) {
          resources.observed = true;
          observation.emplace(&resources.activity);
        }
        if (!replace_ && !rebind_ && !revalidate_ && config_.samples) {
          const auto admission = admission_.get_token();
          lock.unlock();
          const auto reserving = observation ? common::system::steady_clock_now_ns() : 0;
          credit = config_.samples->Reserve(admission);
          if (observation) {
            resources.sample_requested = true;
            resources.sample_ns = common::system::steady_clock_now_ns() - reserving;
          }
          lock.lock();
          if (stop.stop_requested() || admission.stop_requested() || replace_ || rebind_ ||
              !active() || decisions.failure || decisions.generation ||
              release->status() != cudaSuccess)
            continue;
        }
        prepare_next = false;
        replace = std::exchange(replace_, false);
        revalidate = std::exchange(revalidate_, false) && !replace;
        rebind = std::exchange(rebind_, false);
        routes = routes_;
        if (replace)
          factories = std::move(providers_);
        else if (!rebind && !revalidate) {
          await_source = !pending_;
          if (!await_source && !progress_->latest().admits(pending_->arrival)) {
            performance::SourceMeasurement::record(pending_->arrival,
                                                   performance::SourceDisposition::StalePending);
            pending_.reset();
            if (performance_)
              performance_->model_dropped();
            continue;
          }
          lane->input = await_source ? latest_ : std::move(pending_);
        }
        cancelled = revalidate ? admission_.get_token() : installation_.get_token();
        generation = generation_;
        regions = regions_;
      }
      try {
        if (replace || rebind || revalidate) {
          if (!clear_pipeline())
            return;
          if (replace) {
            results_->retire_idle();
            installed = generation;
          }
          std::array<std::size_t, kLiveModelSlots> counts{};
          for (const auto& route : *routes)
            ++counts.at(route.slot);
          // Release superseded weights before acquiring replacements. A model
          // without an assigned crop keeps one prepared context for later edits.
          bool selected = false;
          for (std::size_t i = 0; i < lane->models.size(); ++i) {
            auto& model = lane->models[i];
            counts[i] = std::max(std::size_t{1}, counts[i]);
            const bool reuse = !replace || (factories[i].create && factories[i].identity &&
                                            factories[i].identity == model.factory.identity &&
                                            model.state.phase == LiveModelPhase::Ready);
            if (!trim(model, reuse ? counts[i] : 0))
              return;
            if (!reuse)
              model.state = {};
            if (replace)
              model.factory = std::move(factories[i]);
            selected |= bool(model.factory.create);
          }
          if (!selected || release->status() != cudaSuccess)
            continue;
          const auto preparing = [&](bool active) {
            if (replace && config_.source == LiveSource::Screen)
              common::logging::observe("live", spdlog::level::trace, [&](auto& log) {
                log.trace(
                    R"({{"event":"live.analysis.preparing","generation":{},"active":{},"steady_ns":{}}})",
                    generation, active, common::system::steady_clock_now_ns());
              });
          };
          LiveModelState next;
          preparing(true);
          for (std::size_t i = 0; i < lane->models.size() && !cancelled.stop_requested(); ++i) {
            auto& model = lane->models[i];
            if (!model.factory.create)
              continue;
            const auto retained = model.executions.size();
            try {
              if (revalidate || replace)
                for (const auto& execution : model.executions)
                  execution.provider->VerifyAdmission(cancelled);
              model.Prepare(counts[i], lane->observed_installations, cancelled);
            } catch (...) {
              const auto error = std::current_exception();
              if (AnalysisFailure::Classify(error).physical != cudaSuccess)
                throw;
              if (cancelled.stop_requested() && revalidate) {
                if (!trim(model, retained))
                  return;
                break;
              }
              if (!trim(model, 0))
                return;
              model.state = {
                LiveModelPhase::Failed,
                std::string(common::types::exception_message(
                    error, "Live model failed", "Live model threw a nonstandard exception"))};
            }
            next.slots[i] = model.state;
            if (replace) {
              {
                std::lock_guard lock(mutex_);
                if (!cancelled.stop_requested() && !replace_)
                  state_.slots[i] = model.state;
              }
              changed_();
            }
          }
          preparing(false);
          if (!cancelled.stop_requested()) {
            lane->Bind(*routes, next);
            if (replace)
              startup = std::ranges::all_of(
                            lane->providers,
                            [](const auto& provider) { return !provider || provider->primed(); })
                            ? ForwardStartup::Primed
                            : ForwardStartup::Cold;
          }
          {
            std::lock_guard lock(mutex_);
            if (!cancelled.stop_requested() && !replace_ && !rebind_) {
              state_ = std::move(next);
              if (state_.phase == LiveModelPhase::Ready)
                InstallProgress(stop);
              else
                ClearFailedModel();
            } else if (revalidate && enabled_ && !replace_ && state_.phase == LiveModelPhase::Ready)
              revalidate_ = true;
          }
          changed_();
          continue;
        }
        const auto arrival = lane->input->arrival;
        lane->input = LiveRawFrameCache::retain(std::move(lane->input));
        if (!lane->input) {
          if (!await_source)
            performance::SourceMeasurement::record(arrival,
                                                   performance::SourceDisposition::ResultPressure);
          if (performance_ && !await_source)
            performance_->model_dropped();
          changed_();
          continue;
        }
        if (regions.empty())
          regions.push_back({0, 0, lane->input->width, lane->input->height});
        if (regions.size() != lane->providers.size())
          throw std::logic_error("Live crop routing differs from the admitted layout");
        const auto lease_start = observation ? common::system::steady_clock_now_ns() : 0;
        auto [storage, raw, slot] = results_->reserve();
        if (observation)
          resources.result_ns = common::system::steady_clock_now_ns() - lease_start;
        if (!storage) {
          if (!await_source)
            performance::SourceMeasurement::record(lane->input->arrival,
                                                   performance::SourceDisposition::ResultPressure);
          if (performance_ && !await_source)
            performance_->model_dropped();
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
        bool prepared{};
        try {
          prepared = pipeline.Prepare(lane->input, generation, slot, lane->providers, lane->streams,
                                      output);
        } catch (...) {
          const auto crop = pipeline.preparing_crop();
          const auto error = std::current_exception();
          if (!lane->routing || !crop || AnalysisFailure::Classify(error).physical != cudaSuccess)
            throw;
          const auto id = (*routes)[*crop].slot;
          bool independent = false;
          for (std::size_t i = 0; i < regions.size(); ++i)
            independent |= lane->providers[i] && (*routes)[i].slot != id;
          if (!independent)
            throw;
          if (!settle() ||
              !exclude(*crop,
                       std::string(common::types::exception_message(
                           error, "Live model failed", "Live input preparation failed")),
                       generation))
            return;
          changed_();
        }
        std::uint64_t started{};
        if (await_source) {
          Publication next;
          if (prepared && pipeline.CanPublish(lane->input)) {
            // All sample, output, input, scratch and configuration reservations
            // now exist. This arm precedes the incoming producer generation.
            const auto arming = observation ? common::system::steady_clock_now_ns() : 0;
            pipeline.Arm(lane->input);
            if (observation)
              resources.arm_ns = common::system::steady_clock_now_ns() - arming;
            {
              std::unique_lock lock(mutex_);
              const auto interrupted = [&] {
                return stop.stop_requested() || pending_ || !enabled_ ||
                       generation_ != generation || replace_ || decisions.failure ||
                       decisions.generation || release->status() != cudaSuccess;
              };
              if (!interrupted()) {
                publication_.subscriber = &pipeline;
                work_.wait(lock, stop, [&] { return publication_.delivered || interrupted(); });
                publication_.subscriber = nullptr;
                // A grant already checked out has physical custody even if stop,
                // withdrawal or replacement arrived during the producer submission.
                if (publication_.input)
                  work_.wait(lock, [&] { return publication_.delivered; });
                next = std::exchange(publication_, {});
              }
            }
            if (!next.input)
              pipeline.Withdraw();
          }
          lane->input = std::move(next.input);
          if (!lane->input) {
            lane->output.reset();
            continue;
          }
          if (next.error)
            std::rethrow_exception(next.error);
          started = next.start;
        } else {
          std::lock_guard lock(mutex_);
          // Setup can include first-use capture. Never start an obsolete input
          // once a more recent compatible generation is waiting.
          if (!enabled_ || generation_ != generation || cancelled.stop_requested() ||
              stop.stop_requested() || !progress_->latest().admits(lane->input->arrival) ||
              (prepared && pending_)) {
            performance::SourceMeasurement::record(
                lane->input->arrival, enabled_ && generation_ == generation &&
                                              !cancelled.stop_requested() && !stop.stop_requested()
                                          ? performance::SourceDisposition::Superseded
                                          : performance::SourceDisposition::PreparationInterrupted);
            lane->input.reset();
            lane->output.reset();
            if (performance_)
              performance_->model_dropped();
            continue;
          }
        }
        auto& input = *lane->input;
        runtime::AnalysisRequest request{
          .identity = {input.frame.sequence, input.frame.session},
          .captured_ns = input.captured_ns,
          .source = {{input.pixels,
                      input.remaining_bytes(),
                      {3, {input.height, input.width, DeviceFrameView::channels}},
                      runtime::AnalysisElementType::Uint8},
                     input.pitch_bytes,
                     input.width,
                     input.height,
                     DeviceFrameView::channels,
                     device,
                     input.clean_order,
                     input.requested_order},
          .source_ready = {device, reinterpret_cast<std::uintptr_t>(input.ready),
                           reinterpret_cast<std::uintptr_t>(input.stream)},
          .regions = {},
          .annotations = {},
          .cancellation = cancelled,
          .measure_detector = true};
        // Reserve the notification before inference so a compact readback refusal
        // can still deliver the exact completed source.
        auto completion = std::shared_ptr<LiveDetectionCompletion>(
            new LiveDetectionCompletion(lane->input, {lane->output, &output}, origin, generation,
                                        lane->catalog, lane->routing.get()));
        if (!started)
          started = common::system::steady_clock_now_ns();
        const auto observe_start = [&] {
          if (started)
            common::logging::observe("live", spdlog::level::trace, [&](auto& log) {
              log.trace(
                  R"({{"event":"live.analysis.started","session":{},"frame":{},"generation":{},"installation":{},"started_ns":{}}})",
                  input.frame.session, input.frame.sequence, generation, installed, started);
            });
        };
        // A pre-armed device graph may settle without issuing any provider work.
        // Only its receipt can confirm the call at the original submission time.
        if (!await_source)
          observe_start();
        auto* base = performance::LiveMeasurement::configured();
        auto* sample_window = base ? base->at(started) : nullptr;
        if (performance::AnalysisMeasurement::at(sample_window))
          for (auto& annotation : output)
            annotation.ranking.emplace();
        // Submit every crop on its own retained stream before observing any completion.
        // The source lease and all outputs remain owned by this frame until every lane settles.
        if (prepared && !await_source)
          pipeline.Submit(input, lane->streams);
        submissions.clear();
        submissions.reserve(regions.size());
        if (!pipeline.Captured())
          for (std::size_t i = 0; i < regions.size(); ++i) {
            if (!lane->providers[i]) {
              submissions.emplace_back();
              completion->incomplete_ = true;
              continue;
            }
            request.prepared_input = prepared ? pipeline.Destination(i) : nullptr;
            request.regions = {&regions[i], 1};
            request.annotations = {&output[i], 1};
            submissions.push_back(lane->providers[i]->Analyze(request));
            if (prepared && submissions.back().terminal() == runtime::AnalysisTerminal::Completed)
              pipeline.EndBranch(i, lane->streams[i]);
          }
        auto terminal = runtime::AnalysisTerminal::Completed;
        auto physical = runtime::kRuntimeSuccess;
        bool issued = false, released = true, measured = true;
        runtime::DetectorExecution detector{};
        LiveCandidateProduct::CropFailures invalid{};
        if (pipeline.Captured()) {
          detector = pipeline.Finish(output, lane->routing ? std::span{invalid}.first(output.size())
                                                           : std::span<const char*>{});
          if (pipeline.disposition() != detail::DeviceFrameDisposition::Completed) {
            common::logging::observe("live", spdlog::level::trace, [&](auto& log) {
              log.trace(
                  R"({{"event":"live.analysis.unissued","session":{},"frame":{},"generation":{},"installation":{},"submitted_ns":{},"disposition":{}}})",
                  input.frame.session, input.frame.sequence, generation, installed, started,
                  std::to_underlying(pipeline.disposition()));
            });
            // A source already visible before arming can still be the newest
            // pending host candidate. Never requeue superseded generations.
            std::lock_guard lock(mutex_);
            const bool unissued =
                pipeline.disposition() == detail::DeviceFrameDisposition::Cancelled;
            const bool current = unissued && enabled_ && generation == generation_ && !replace_ &&
                                 !stop.stop_requested() && !cancelled.stop_requested() &&
                                 progress_->latest().admits(input.arrival);
            if (current && !pending_) {
              performance::SourceMeasurement::record(
                  input.arrival, performance::SourceDisposition::CancelledRetry);
              pending_ = lane->input;
            } else {
              const bool overtaken = current && pending_ &&
                                     pending_->arrival.session == input.arrival.session &&
                                     pending_->arrival.ordinal > input.arrival.ordinal;
              performance::SourceMeasurement::record(
                  input.arrival, unissued && !overtaken
                                     ? performance::SourceDisposition::Cancelled
                                     : performance::SourceDisposition::Superseded);
              if (performance_)
                performance_->model_dropped();
            }
            lane->input.reset();
            lane->output.reset();
            continue;
          }
          if (await_source)
            observe_start();
          measured = detector.valid();
          issued = true;
          if (std::ranges::any_of(invalid, [](auto cause) { return cause != nullptr; }))
            terminal = runtime::AnalysisTerminal::InvalidInput;
        }
        for (std::size_t i = 0; i < submissions.size(); ++i) {
          auto& result = submissions[i];
          auto& provider = lane->providers[i];
          if (!provider)
            continue;
          const bool completed = result.terminal() == runtime::AnalysisTerminal::Completed;
          issued |= completed;
          runtime::DetectorExecution crop{};
          if (completed && !provider->ReleaseAfterCompletion(std::move(result), &crop)) {
            if (lane->routing && result.terminal() == runtime::AnalysisTerminal::InvalidInput)
              invalid[i] = "Live analysis survivor count exceeds output capacity";
            else
              released = false;
          }
          measured &= detector.include(crop);
          if (result.terminal() != runtime::AnalysisTerminal::Completed)
            terminal = result.terminal();
          auto status = provider->physical_status();
          if (status == runtime::kRuntimeSuccess && !completed)
            status = cudaStreamSynchronize(lane->streams[i]);
          if (physical == runtime::kRuntimeSuccess)
            physical = status;
        }
        if (physical != runtime::kRuntimeSuccess ||
            (!released && terminal == runtime::AnalysisTerminal::Completed))
          terminal = runtime::AnalysisTerminal::ExecutionFailure;
        if (prepared && !pipeline.Captured() && terminal == runtime::AnalysisTerminal::Completed)
          pipeline.SettleBranches();
        if (lane->routing && issued && released && physical == runtime::kRuntimeSuccess &&
            terminal != runtime::AnalysisTerminal::Completed && !cancelled.stop_requested()) {
          if (!settle())
            return;
          for (std::size_t i = 0; i < output.size(); ++i) {
            if (!lane->providers[i])
              continue;
            if (invalid[i]) {
              if (!exclude(i, invalid[i], generation))
                return;
            } else if (!submissions.empty() &&
                       submissions[i].terminal() != runtime::AnalysisTerminal::Completed) {
              if (!exclude(i,
                           "Live analysis submission failed (status " +
                               std::to_string(std::to_underlying(submissions[i].terminal())) + ")",
                           generation))
                return;
            }
          }
          if (std::ranges::none_of(lane->providers,
                                   [](const auto& provider) { return bool(provider); }))
            throw std::runtime_error("All routed Live models failed");
          prepared = false;
          completion->incomplete_ = true;
          terminal = runtime::AnalysisTerminal::Completed;
        }
        const auto ended = common::system::steady_clock_now_ns();
        if (base && terminal == runtime::AnalysisTerminal::Completed) {
          if (auto* inventory = performance::AnalysisMeasurement::configured())
            inventory->completed.fetch_add(1, std::memory_order_relaxed);
          if (auto* source = performance::AnalysisMeasurement::source(input.arrival))
            source->settled.add(
                {{input.arrival, generation, measured ? detector.end_ns : 0}, ended});
        }
        if (auto* ended_window = base ? base->at(ended) : nullptr;
            ended_window && ended_window == sample_window)
          if (auto* analysis = performance::AnalysisMeasurement::at(ended_window))
            observe_treatment(
                *analysis, input, *lane, generation, installed, request.measure_detector,
                terminal == runtime::AnalysisTerminal::Completed && measured ? detector.end_ns : 0,
                ended);
        const AnalysisTiming timing{installed, started, ended};
        if (terminal == runtime::AnalysisTerminal::Completed) {
          for (auto& annotation : output)
            annotation.count.SetKnown(annotation.count.value(), annotation.value_capacity);
          std::unique_lock lock(mutex_);
          if (prepared && base && sample_window && base->at(ended) == sample_window) {
            if (measured)
              resources.forward_ns = detector.end_ns - detector.begin_ns;
            pipeline.Observe(
                performance::GpuMeasurement::at(sample_window), input, started, output_bytes,
                {{input.arrival, generation, measured ? detector.end_ns : 0}, ended}, resources);
          }
          if (generation_ == generation && !replace_) {
            const bool launched = state_.dispatch.device_launched;
            if (state_.dispatch != pipeline.facts())
              state_.dispatch = pipeline.facts();
            state_.dispatch.device_launched |= launched && state_.dispatch.device_eligible;
            prepare_next = prepared && pipeline.CanPublish(lane->input);
          }
          if (measured)
            completion->detector_ = detector;
          if (performance_ && generation_ == generation && !replace_ &&
              !cancelled.stop_requested() && !stop.stop_requested()) {
            performance_->inferred(started, ended);
            performance_->detector(input.arrival, completion->detector_);
          }
          // If the preceding decision is still running, this completed forward
          // occupies the provider stage. Nothing may replace it or issue a third.
          work_.wait(lock, [&] { return !decisions.initial || decisions.failure; });
          if (decisions.failure)
            break;
          if (decisions.generation == generation && lane->routing) {
            if (!retire_invalid(lock))
              return;
            completion->incomplete_ = true;
          }
          const auto active = active_slots();
          if (active.none())
            throw std::runtime_error("All routed Live models failed");
          decisions.initial.emplace(std::move(completion), std::move(raw), std::move(credit),
                                    cancelled, timing,
                                    std::exchange(startup, ForwardStartup::Steady),
                                    std::span{output}, active, lane->routing);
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
          if (terminal == runtime::AnalysisTerminal::InvalidInput)
            throw std::runtime_error("Live analysis survivor count exceeds output capacity");
          throw std::runtime_error("Live provider rejected its completed output");
        }
        if (terminal != runtime::AnalysisTerminal::Completed &&
            terminal != runtime::AnalysisTerminal::Cancelled &&
            terminal != runtime::AnalysisTerminal::Refused)
          throw std::runtime_error("Live analysis submission failed (status " +
                                   std::to_string(std::to_underlying(terminal)) + ")");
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
        if (!settle())
          std::rethrow_exception(error);
        if (failure.capacity && !replace && !rebind && !revalidate) {
          refuse(generation,
                 std::string(common::types::exception_message(
                     error, "Live analysis capacity unavailable", "Live allocation refused")));
          lane->output.reset();
          lane->input.reset();
          continue;
        }
        bool retire = false;
        {
          std::lock_guard lock(mutex_);
          if (revalidate && cancelled.stop_requested() && enabled_ && !replace_ &&
              state_.phase == LiveModelPhase::Ready)
            revalidate_ = true;
          if (!cancelled.stop_requested() && !replace_ && (replace || generation == generation_)) {
            retire = true;
            ClearFailedModel();
            fail_models(state_, std::string(common::types::exception_message(
                                    error, "Live model failed",
                                    "Live model threw a nonstandard exception")));
          }
        }
        if (lane->output)
          for (auto& annotation : lane->output->output)
            annotation.count.Reset();
        if (retire && !retire_provider())
          std::rethrow_exception(error);
        changed_();
      }
      lane->output.reset();
      lane->input.reset();
    }
    // Drain an already completed forward even when Stop interrupts model admission.
    decision_thread.request_stop();
    decision_thread.join();
    if (decisions.failure)
      std::rethrow_exception(decisions.failure);
  } catch (...) {
    worker_failure = std::current_exception();
  }
  // A failed compact read already owns its quarantined storage. Retire this
  // independent provider only on the evidence of its own stream and shutdown.
  if (lane && settle())
    static_cast<void>(retire_provider());
  if (worker_failure)
    std::rethrow_exception(worker_failure);
}
}  // namespace mmltk::backend::media::live
