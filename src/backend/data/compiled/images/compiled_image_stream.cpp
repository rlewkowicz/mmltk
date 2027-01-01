#include "compiled/compiled_image_stream.h"
#include "common/math/checked_arithmetic.h"
#include "storage/file_work_queue.h"
#include <cuda_runtime_api.h>
#include <cuda.h>
#include <spdlog/spdlog.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <limits>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>
#include <unistd.h>
#include "common/io/noexcept_io.h"
#include "common/system/cpu_affinity.h"
#include "common/system/execution_policy.h"
#include "frameworks/gpu/cuda/cuda_error.h"
#include "frameworks/gpu/image/image_failure.h"
#include "compiled/compiled_dataset.h"
#include "compiled/compiled_file_layout.h"
#include "loading/compiled_source_reader.h"
#include "loading/compiled_transfer.h"
#include "loading/data_loading_options.h"
#include "mask_run.h"
#include "common/system/numa_topology.h"
#include "frameworks/gpu/cuda/device_execution.h"
#include "frameworks/gpu/memory/device_dma_pool.h"
#include "frameworks/gpu/memory/dma_backing.h"
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include "frameworks/gpu/memory/device_dma_session.h"
#include "frameworks/gpu/image/device_context.h"
#include "frameworks/gpu/cuda/cuda_priority.h"
#include "frameworks/gpu/memory/pinned_host_buffer.h"
#include "frameworks/gpu/memory/gdr_mapped_buffer.h"
#include "frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
import mmltk.common.logging.mmltk_logging;
import mmltk.common.logging.profile_utils;

namespace mmltk::backend::data {
/// Use the GPU framework for context binding, storage and retirement.
namespace gpu = mmltk::frameworks::gpu;

namespace {
/// Bind the required CUDA context for an operation and restore the previous context on exit or
/// error.
template <class Operation>
void on_context(const CUcontext context, Operation&& operation) {
  if (context == nullptr)
    throw std::logic_error("compiled image stream has no owning CUDA context");
  gpu::ensure_cuda_driver_ok(cuCtxPushCurrent(context), "compiled image stream context binding");
  CUcontext popped = nullptr;
  try {
    operation();
  } catch (...) {
    const auto failure = std::current_exception();
    gpu::ensure_cuda_driver_ok(cuCtxPopCurrent(&popped),
                               "compiled image stream context restoration");
    std::rethrow_exception(failure);
  }
  gpu::ensure_cuda_driver_ok(cuCtxPopCurrent(&popped), "compiled image stream context restoration");
}

/// Isolate optional debug observations from read and retirement failures.
template <class Emit>
void observe_read(Emit&& emit) noexcept {
  // Optional observations never become a read or physical-retirement failure.
  try {
    mmltk::common::logging::debug(std::forward<Emit>(emit));
  } catch (...) {
  }
}
}  // namespace

/// Own a stream buffer's allocation and the policy used to grow it.
struct CompiledImageStream::Buffer::Impl {
  /// Require resolved execution placement for pinned host storage.
  explicit Impl(const bool use_host, const mmltk::common::system::ExecutionPlacement* selected)
      : pinned(use_host) {
    if (selected)
      placement = *selected;
    if (use_host && !selected)
      throw std::invalid_argument("host stream storage requires resolved placement");
  }

  /// Retain the CPU and NUMA selection for future host allocations.
  mmltk::common::system::ExecutionPlacement placement;
  /// Own pinned pages while host bytes are exposed.
  std::unique_ptr<gpu::PinnedHostBuffer> host;
  /// Keep device storage leased until the slot can be retired.
  gpu::DeviceDmaPool::Lease writer;
  /// Expose the active storage base while the allocation remains valid.
  void* address{};
  /// Track the number of addressable bytes before another growth operation.
  std::size_t capacity = 0;
  /// Select the pinned host allocation route.
  bool pinned;
};

CompiledImageStream::Buffer::Buffer(const bool pinned,
                                    const mmltk::common::system::ExecutionPlacement* placement)
    : impl_(std::make_unique<Impl>(pinned, placement)) {
}

// Physical release is explicit after stream settlement. A failed system keeps
// the owning stream in its runtime custody; its buffers are never freed blindly.
CompiledImageStream::Buffer::~Buffer() = default;

void CompiledImageStream::Buffer::ensure_bytes(const std::size_t bytes) {
  auto& state = *impl_;
  if (state.pinned) {
    if (!state.host) {
      CUcontext context{};
      gpu::ensure_cuda_driver_ok(cuCtxGetCurrent(&context), "local pinned host owner context");
      state.host = std::make_unique<gpu::PinnedHostBuffer>(context, state.placement, true);
    }
    state.host->ensure_bytes(bytes);
    state.capacity = state.host->capacity_bytes();
    return;
  }
  // Logical batch capacity only. The device bytes are always leased.
  state.capacity = std::max(state.capacity, bytes);
}

void* CompiledImageStream::Buffer::data() const noexcept {
  return impl_->host ? impl_->host->data() : impl_->address;
}

std::size_t CompiledImageStream::Buffer::capacity_bytes() const noexcept {
  return impl_->capacity;
}

bool CompiledImageStream::Buffer::owns_allocation() const noexcept {
  return impl_->host && impl_->host->data();
}

int CompiledImageStream::Buffer::reset() noexcept {
  if (impl_->host) {
    const auto error = impl_->host->ReleaseSettled();
    if (error == CUDA_SUCCESS)
      impl_->capacity = 0;
    return error == CUDA_SUCCESS ? cudaSuccess : cudaErrorUnknown;
  }
  try {
    retire();
  } catch (...) {
    return cudaErrorUnknown;
  }
  impl_->capacity = 0;
  return cudaSuccess;
}

bool CompiledImageStream::Buffer::begin_write(gpu::DeviceDmaPool& pool, std::size_t bytes) {
  if (!bytes || bytes > gpu::kDmaSlotBytes)
    return false;
  auto writer =
      pool.Reserve(CompiledSourceReader::legacy_request(static_cast<unsigned>(bytes)), true);
  if (!writer) {
    if (!pool.available())
      throw std::runtime_error("compiled source capacity revoked");
    return false;
  }
  impl_->address = reinterpret_cast<void*>(writer.Submit().address);
  impl_->writer = std::move(writer);
  return true;
}

void CompiledImageStream::Buffer::retire() {
  if (impl_->writer)
    impl_->writer.Complete({.original = true, .visible = true, .valid_payload = false});
  impl_->address = nullptr;
}

void CompiledImageStream::Buffer::write(std::size_t offset, std::span<const std::byte> bytes) {
  impl_->writer.WriteGdr(static_cast<std::uint32_t>(offset), bytes);
}

/// Coordinate asynchronous slot preparation, bounded reads, uploads and physical retirement.
struct CompiledImageStream::Impl {
  /// Dispatch work backed by stable stream-owned task storage.
  using BorrowedTask = mmltk::common::concurrency::WorkerPool::BorrowedTask;
  /// Track how a slot advances from submission to its terminal read notification.
  enum class ReadStage {
    /// Make the slot unavailable for further read dispatch until a new submission.
    Idle,
    /// Resolve source ranges and prepare the transfer route.
    Preparing,
    /// Wait for capacity to prefault the next file range.
    PrefaultWaiting,
    /// Keep the file range assigned to the prefault worker.
    PrefaultRunning,
    /// Wait for the file queue to return ownership of the operation.
    PrefaultReturning,
    /// Distribute used byte ranges among available gather tasks.
    Gathering,
    /// Deliver the terminal read result once all constituent work is settled.
    Finishing
  };

  /// Describe one reusable bounded portion of a slot's gather work.
  struct GatherTask {
    /// Bind the pool callback to a stable stream and task index.
    GatherTask(CompiledImageStream* owner, std::size_t index)
        : dispatch(owner, index, [](void* context, std::size_t task) {
            static_cast<CompiledImageStream*>(context)->gather_chunk(task);
          }) {}

    /// Carry the borrowed callback through the worker queue.
    BorrowedTask dispatch;
    /// Remember the first assigned range independently of later slot progress.
    CompiledDataset::UsedRangeCursor cursor;
    /// Identify which slot owns this chunk.
    std::size_t slot = 0;
    /// Limit this assignment to a byte count drawn from the slot cursor.
    std::size_t bytes = 0;
    /// Prevent redispatch until the worker returns its assignment.
    bool active = false;
  };

  /// Keep all read, transfer and consumer state for one physical storage position.
  struct Slot {
    /// Bind the slot to its stream and prepare optional host execution policy.
    explicit Slot(const mmltk::common::system::ExecutionPlacement& placement, bool demanded_host,
                  CompiledImageStream* stream_owner, std::size_t slot_index)
        : host(true, &placement),
          metadata(true, &placement),
          labels(true, &placement),
          owner(stream_owner),
          index(slot_index),
          dispatch(stream_owner, slot_index, [](void* context, std::size_t slot) {
            static_cast<CompiledImageStream*>(context)->read_slot(slot);
          }) {
      if (demanded_host)
        host_policy.emplace(mmltk::common::system::ExecutionPolicyRequest{
          placement.cpus, {}, 0, placement.numa_node, -10, true});
    }

    /// Stage pixels in pinned memory when host materialization is required.
    Buffer host;
    /// Provide pinned storage for auxiliary batch data.
    Buffer metadata;
    /// Own the host bytes backing annotation views.
    Buffer labels;
    /// Apply the resolved host placement for demanded reads.
    std::optional<mmltk::common::system::PreparedExecutionPolicy> host_policy;
    /// Expose decoded label views while their backing bytes remain retained.
    std::vector<ImageAnnotations> annotations;
    /// Step between label regions for consecutive requests in bytes.
    std::size_t label_pitch = 0;
    /// Retain the image requests through asynchronous completion.
    std::vector<CompiledImageRead> reads;
    /// Borrow the enclosing stream for worker callbacks.
    CompiledImageStream* owner;
    /// Address the matching device buffer and event pair.
    std::size_t index;
    /// Schedule preparation and finishing on the borrowed worker pool.
    BorrowedTask dispatch;
    /// Record the next action eligible for read dispatch.
    ReadStage stage = ReadStage::Idle;
    /// Prevent duplicate scheduling while a slot callback owns the transition.
    bool dispatched = false;
    /// Count chunks still in flight before read completion.
    std::size_t gathers = 0;
    /// Track remaining payload ranges to distribute.
    CompiledDataset::UsedRangeCursor cursor;
    /// Advance prefault ranges independently of actual data gathering.
    CompiledDataset::UsedRangeCursor preparation;
    /// Borrow the dataset until the read has settled.
    const CompiledDataset* source = nullptr;
    /// Receive the terminal result of the logical read.
    ReadObserver observer;
    /// Receive the outcome of physical upload completion.
    CompletionObserver transfer_observer;
    /// Propagate a cancellation decision to concurrent read tasks.
    std::atomic<bool> cancelled{false};
    /// Keep storage borrowed until the logical read reaches its terminal transition.
    bool reading = false;
    /// Count read notifications that have yet to return.
    std::size_t read_callbacks = 0U;
    /// Count outstanding physical completion callbacks.
    std::size_t callbacks = 0U;
    /// Delay the slot's consumer callback until its upload notifications finish.
    std::size_t transfer_callbacks = 0U;
    /// Remember whether the slot produced a successful read.
    bool read = false;
    /// Indicate that the host pixel view is ready to be borrowed.
    bool host_materialized = false;
    /// Route pixel ranges through the selected reader instead of the ordinary gather copy.
    bool ranged = false;
    /// Request device storage retirement once outstanding users release the slot.
    bool unused = false;
    /// Retain the selected source route for asynchronous transfers.
    std::shared_ptr<CompiledSourceReader> reader;
    /// Coordinate cancellation of the current slot's source operations.
    std::stop_source stop{std::nostopstate};
    /// Observe the submission's stop token or the configured default.
    std::stop_token demand;
    /// Preserve a worker exception for the terminal read notification.
    std::exception_ptr read_failure;
    /// Fence upload work before releasing transfer resources.
    cudaEvent_t transfer = nullptr;
    /// Fence downstream GPU use before recycling the slot.
    cudaEvent_t consumer = nullptr;
    /// Guard against recording a second transfer on a pending event.
    bool transfer_pending = false;
    /// Guard against overlapping consumer completions for this slot.
    bool consumer_pending = false;
    /// Retain storage after work was submitted without a covering event.
    bool unfenced = false;
    /// Identify the stream that must settle an unfenced upload.
    cudaStream_t unfenced_stream = nullptr;

    /// Test whether an event or partial submission still owns device storage.
    [[nodiscard]] bool gpu_pending() const noexcept {
      return transfer_pending || consumer_pending || unfenced;
    }

    /// Include logical read ownership in the physical reuse check.
    [[nodiscard]] bool borrowed() const noexcept { return reading || gpu_pending(); }
  };

  /// Pair one pending GPU fence with its completion notification.
  struct Completion {
    /// Resolve the event and storage belonging to this job.
    std::size_t slot = 0;
    /// Notify the caller when the corresponding work settles.
    CompletionObserver observer;
  };

  /// Retire one class of GPU events in a dedicated bounded ring.
  struct CompletionQueue {
    /// Keep one preallocated completion entry per physical slot.
    std::vector<Completion> jobs;
    /// Index the next event to retire.
    std::size_t head = 0;
    /// Count recorded events waiting for the completion thread.
    std::size_t queued = 0;
    /// Count notifications and event waits currently being processed.
    std::size_t active = 0;
    /// Signal that context binding and worker setup succeeded.
    bool started = false;
    /// Run completion processing independently of the read pool.
    std::thread worker;

    /// Require both queued and active work to drain before shutdown.
    [[nodiscard]] bool idle() const noexcept { return queued == 0U && active == 0U; }
  };

  /// Resolve placement, validate the worker pool and preallocate slot and task storage.
  explicit Impl(Config configuration, CompiledImageStream* owner)
      : config(std::move(configuration)),
        execution(config.execution
                      ? *config.execution
                      : gpu::resolve_device_execution(
                            config.device, mmltk::common::system::NumaTopology::Capture(),
                            config.loading.numa_node, config.cpu_affinity)),
        cpus(execution.placement.cpus),
        private_pool(!config.reader_pool),
        pool(config.reader_pool ? config.reader_pool
                                : std::make_shared<mmltk::common::concurrency::WorkerPool>(
                                      config.workers, cpus, "compiled-read", config.slots,
                                      &execution.placement, true)),
        slots(config.slots),
        devices(config.slots) {
    if (execution.device != config.device ||
        (config.loading.numa_node >= 0 &&
         config.loading.numa_node != execution.placement.numa_node))
      throw std::invalid_argument("compiled stream placement contradicts selected GPU/NUMA node");
    for (std::size_t worker = 0; worker < pool->size(); ++worker) {
      const auto& policy = pool->policy(worker);
      if (policy.numa_node != execution.placement.numa_node || policy.affinity.empty() ||
          !std::ranges::all_of(policy.affinity, [&](const int cpu) {
            return std::ranges::find(cpus, cpu) != cpus.end();
          }))
        throw std::invalid_argument("compiled reader pool contradicts selected CPU/NUMA placement");
      mmltk::common::logging::debug([&](auto& log) {
        log.debug(
            "event=execution.placement owner=compiled-read device={} pci={} node={} eligible={} "
            "worker={} "
            "cpu={} nice={} scheduler={} io_class={} io_priority={}",
            execution.device, execution.pci_identity, execution.placement.numa_node,
            mmltk::common::system::format_cpu_list(cpus), worker, policy.affinity.front(),
            policy.nice_value, policy.scheduler_policy, policy.io_class, policy.io_priority_data);
      });
    }
    for (std::size_t index = 0; index < slots.size(); ++index)
      slots[index] = std::make_unique<Slot>(execution.placement, true, owner, index);
    const auto task_count = std::min(config.workers, pool->size());
    tasks.reserve(task_count);
    for (std::size_t task = 0; task < task_count; ++task)
      tasks.push_back(std::make_unique<GatherTask>(owner, task));
    if (config.storage_growth.grown)
      config.storage_growth.grown(config.storage_growth.context, StorageKind::ReadTasks, 0, 0,
                                  task_count * sizeof(GatherTask));
    if (config.prefault)
      files = std::make_unique<detail::FileWorkQueue>(
          *pool, std::min(task_count, slots.size()),
          detail::FileWorkQueue::RuntimeReadiness{
            owner, [](void* stream, void* operation) noexcept {
              static_cast<CompiledImageStream*>(stream)->prefault_returned(
                  static_cast<Slot*>(operation)->index);
            }});
    for (auto& device : devices)
      device = std::make_unique<Buffer>(false);
    for (auto& queue : completions)
      queue.jobs.resize(config.slots);
  }

  /// Retain submission, placement, transfer and observer settings.
  Config config;

  /// Report a capacity increase to the growth observer only after storage preparation.
  template <class Storage, class Operation>
  void prepare_storage(StorageKind kind, std::size_t index, Storage& storage,
                       Operation&& operation) {
    const auto observer = config.storage_growth;
    if (!observer.grown) {
      operation();
      return;
    }
    const auto capacity = [&] {
      if constexpr (requires { storage.capacity_bytes(); })
        return storage.capacity_bytes();
      else
        return storage.capacity() * sizeof(typename Storage::value_type);
    };
    const auto before = capacity();
    operation();
    const auto after = capacity();
    if (after > before)
      observer.grown(observer.context, kind, index, before, after);
  }

  /// Keep the resolved GPU identity and execution placement together.
  gpu::DeviceExecution execution;
  /// Constrain read and completion workers to the selected processors.
  std::vector<int> cpus;
  /// Distinguish internally provisioned workers from a supplied pool.
  bool private_pool;
  /// Retain the workers used for dispatch and gathering.
  std::shared_ptr<mmltk::common::concurrency::WorkerPool> pool;
  /// Keep each physical slot at a stable address for borrowed callbacks.
  std::vector<std::unique_ptr<Slot>> slots;
  /// Reuse a bounded set of independently scheduled gather chunks.
  std::vector<std::unique_ptr<GatherTask>> tasks;
  /// Provide asynchronous prefaulting when the configuration enables it.
  std::unique_ptr<detail::FileWorkQueue> files;
  /// Rotate the starting slot for read dispatch.
  std::size_t next_slot = 0;
  /// Count dispatched read work that must return before draining.
  std::size_t read_workers = 0;
  /// Retain one device buffer per slot.
  std::vector<std::unique_ptr<Buffer>> devices;
  /// Borrow the active device allocation pool.
  gpu::DeviceDmaPool* arena{};
  /// Own the imported pool when the stream supplies that storage.
  std::unique_ptr<gpu::DeviceDmaPool> imported;
  /// Share the source reader admitted for the current dataset.
  std::shared_ptr<CompiledSourceReader> selected;
  /// Identify the dataset associated with the active reader.
  const CompiledDataset* admitted_dataset{};
  /// Keep the admitted source generation alive across submissions.
  std::shared_ptr<const void> admitted_generation;

  /// Test whether the selected comparison route stages through host memory.
  bool h2d() const noexcept { return config.loading.comparison() == SourceTransfer::H2d; }

  /// Remember the CUDA context that owns stream resources.
  CUcontext context = nullptr;
  /// Issue asynchronous uploads on the stream's copy queue.
  cudaStream_t copy = nullptr;
  /// Record that GPU resources have been prepared.
  bool initialized = false;
  /// Protect slot transitions, completion queues and failure state.
  std::mutex mutex;
  /// Serialize changes to the submission path.
  std::mutex submission;
  /// Wake workers and drain waiters after state transitions.
  std::condition_variable changed;
  /// Separate upload and consumer queues so unrelated consumers cannot stall transfer retirement.
  std::array<CompletionQueue, 2> completions;
  /// Prevent new consumer events while shutdown is underway.
  bool stopping = false;
  /// Let completion threads exit once no further reads can enqueue work.
  bool reads_drained = false;
  /// Preserve the first failure for subsequent operations.
  std::exception_ptr failure;
  /// Prevent normal storage retirement when physical completion is uncertain.
  bool completion_failed = false;

  /// Record the appropriate stream event and queue its observer, rejecting duplicate or excess
  /// work.
  void enqueue(const std::size_t index, const bool consumer, cudaStream_t stream,
               CompletionObserver observer) {
    std::lock_guard lock(mutex);
    if (failure)
      std::rethrow_exception(failure);
    auto& slot = *slots.at(index);
    auto& pending = consumer ? slot.consumer_pending : slot.transfer_pending;
    auto& queue = completions[consumer];
    if ((consumer ? stopping : reads_drained) || pending || queue.queued == queue.jobs.size())
      throw std::logic_error("compiled image completion capacity unavailable");
    const auto record = consumer ? config.record_consumer : &cudaEventRecord;
    gpu::ensure_cuda_ok(record(consumer ? slot.consumer : slot.transfer, stream),
                        "compiled image completion event");
    queue.jobs[(queue.head + queue.queued) % queue.jobs.size()] = {index, observer};
    pending = true;
    ++slot.callbacks;
    if (!consumer)
      ++slot.transfer_callbacks;
    if (slot.unfenced && slot.unfenced_stream == stream)
      slot.unfenced = false;
    ++queue.queued;
    changed.notify_all();
  }

  /// Release unused device storage after GPU completion, with read ownership settled by the caller.
  void retire_if_unused(Slot& slot) {
    if (slot.unused && !completion_failed && !slot.gpu_pending())
      devices[slot.index]->retire();
  }

  /// Remember the first retirement error and inhibit unsafe buffer reuse.
  void physical_failure(const std::exception_ptr& error) noexcept {
    completion_failed = true;
    if (!failure)
      failure = error;
  }

  /// Synchronize a slot's uncovered upload before allowing storage retirement.
  void settle_unfenced(Slot& slot) {
    cudaStream_t stream = nullptr;
    {
      std::lock_guard lock(mutex);
      if (!slot.unfenced)
        return;
      stream = slot.unfenced_stream;
    }
    gpu::ensure_cuda_ok(cudaStreamSynchronize(stream), "compiled image partial upload settlement");
    std::lock_guard lock(mutex);
    slot.unfenced = false;
    retire_if_unused(slot);
  }

  /// Settle every partially submitted upload before releasing stream resources.
  void settle_unfenced() {
    for (auto& slot : slots)
      settle_unfenced(*slot);
  }

  /// Wait for one queued event and notify its observer in per-slot transfer order.
  void complete_one(std::unique_lock<std::mutex> lock, bool consumer,
                    std::exception_ptr error = {}) {
    auto& queue = completions[consumer];
    const auto job = queue.jobs[queue.head];
    queue.head = (queue.head + 1) % queue.jobs.size();
    --queue.queued;
    ++queue.active;
    auto& slot = *slots[job.slot];
    // Only this slot's consumer waits for its transfer observer. The
    // independent upload worker can keep retiring unrelated transfers.
    if (consumer)
      changed.wait(lock, [&] { return slot.transfer_callbacks == 0; });
    if (!error) {
      lock.unlock();
      try {
        gpu::ensure_cuda_ok(cudaEventSynchronize(consumer ? slot.consumer : slot.transfer),
                            "compiled image GPU completion");
      } catch (...) {
        error = std::current_exception();
      }
      observe_read([&](auto& log) {
        log.debug("event=compiled.stream.retirement stream={} slot={} consumer={} failed={}",
                  reinterpret_cast<std::uintptr_t>(this), job.slot, consumer, bool(error));
      });
      lock.lock();
    }
    (consumer ? slot.consumer_pending : slot.transfer_pending) = false;
    if (error)
      physical_failure(error);
    else {
      if (consumer)
        slot.unused = true;
      try {
        retire_if_unused(slot);
      } catch (...) {
        error = std::current_exception();
        physical_failure(error);
      }
    }
    lock.unlock();
    if (job.observer.complete)
      job.observer.complete(job.observer.context, job.slot, error);
    lock.lock();
    --slot.callbacks;
    if (!consumer)
      --slot.transfer_callbacks;
    --queue.active;
    lock.unlock();
    changed.notify_all();
  }

  /// Bind the CUDA context and drain completions, propagating worker failure to pending jobs.
  void complete_loop(const bool consumer) noexcept {
    auto& queue = completions[consumer];
    try {
      (void)mmltk::common::system::apply_worker_execution_policy(
          {cpus, consumer ? "compiled-retire" : "compiled-upload", config.workers + consumer,
           execution.placement.numa_node, -10, false});
      gpu::ensure_cuda_driver_ok(cuCtxSetCurrent(context),
                                 "compiled image completion worker context");
      {
        std::lock_guard lock(mutex);
        queue.started = true;
      }
      changed.notify_all();
      for (;;) {
        std::unique_lock lock(mutex);
        changed.wait(lock, [&] { return reads_drained || queue.queued != 0; });
        if (queue.queued == 0)
          return;
        complete_one(std::move(lock), consumer);
      }
    } catch (...) {
      std::unique_lock lock(mutex);
      if (!failure)
        failure = std::current_exception();
      completion_failed |= !queue.idle();
      while (queue.queued) {
        complete_one(std::move(lock), consumer, failure);
        lock = std::unique_lock(mutex);
      }
      lock.unlock();
      changed.notify_all();
    }
  }
};

/// Keep backing state alive if CUDA completion cannot be established at teardown.
struct CompiledImageStream::Retention {
  /// Reserve a terminal lease from the supplied retirement owner or a private one.
  explicit Retention(std::shared_ptr<gpu::TerminalCudaRetirementOwner> authority)
      : terminal(authority ? std::move(authority)
                           : std::make_shared<gpu::TerminalCudaRetirementOwner>(1U)),
        lease(gpu::ReserveTerminalCudaLease(*terminal)) {}

  /// Hand any retained stream state to terminal custody when normal teardown failed.
  ~Retention() noexcept {
    if (state)
      std::move(lease).Install(gpu::TerminalCudaCustody::Share(std::move(state)), cudaErrorUnknown);
  }

  /// Retain the authority responsible for unsafe-to-release CUDA state.
  std::shared_ptr<gpu::TerminalCudaRetirementOwner> terminal;
  /// Reserve capacity before attempting work that may require terminal custody.
  gpu::TerminalCudaRetirementLease lease;
  /// Keep unsettled buffers and callbacks alive beyond stream destruction.
  std::shared_ptr<Impl> state;
};

CompiledImageStream::CompiledImageStream(
    Config config, std::shared_ptr<gpu::TerminalCudaRetirementOwner> retirement) {
  if (!config.settle || !config.record_consumer || config.slots == 0 ||
      config.slots > std::numeric_limits<std::size_t>::max() / 2 || config.workers == 0 ||
      config.workers > static_cast<std::size_t>(std::numeric_limits<int>::max()))
    throw std::invalid_argument("invalid compiled image stream capacity");
  retention_ = std::make_unique<Retention>(std::move(retirement));
  impl_ = std::make_shared<Impl>(std::move(config), this);
}

const gpu::DeviceExecution& CompiledImageStream::execution() const noexcept {
  return impl_->execution;
}

CompiledSourceReader& CompiledImageStream::admit(const CompiledDataset& source,
                                                 std::stop_token stop) {
  if (!impl_->arena)
    throw std::logic_error("compiled image context not bound");
  // The store can be replaced at the same address after a gallery restart.
  // Keep its immutable identity live without dereferencing a retired dataset.
  const void* identity = source.object() ? static_cast<const void*>(source.object().get())
                                         : source.class_catalog().get();
  if (!impl_->selected || impl_->admitted_dataset != &source ||
      impl_->admitted_generation.get() != identity) {
    on_context(impl_->context, [&] {
      impl_->selected = std::make_shared<CompiledSourceReader>(
          source, *impl_->arena, impl_->config.loading,
          DiskQueue{.rank = impl_->config.rank,
                    .compatible_shards = impl_->config.compatible_shards},
          stop.stop_possible() ? stop : impl_->config.stop);
      impl_->admitted_dataset = &source;
      if (source.object())
        impl_->admitted_generation = source.object();
      else
        impl_->admitted_generation = source.class_catalog();
    });
    observe_read([&](auto& log) {
      log.debug("event=compiled.transfer device={} selection={} actual={} reason={}",
                impl_->config.device, static_cast<unsigned>(impl_->config.loading.source_transfer),
                static_cast<unsigned>(impl_->selected->actual()), impl_->selected->reason());
    });
  }
  return *impl_->selected;
}

CompiledSourceReader& CompiledImageStream::reader() const {
  if (!impl_->selected)
    throw std::logic_error("compiled source not admitted");
  return *impl_->selected;
}

CompiledSourceReader* CompiledImageStream::ranges(std::size_t index) const {
  const auto& slot = *impl_->slots.at(index);
  return slot.ranged ? slot.reader.get() : nullptr;
}

void CompiledImageStream::retire_unused(std::size_t index) {
  std::lock_guard lock(impl_->mutex);
  auto& slot = *impl_->slots.at(index);
  slot.unused = true;
  if (!slot.reading)
    impl_->retire_if_unused(slot);
}

void CompiledImageStream::bind_current_context(const gpu::DeviceContext* selected) {
  CUcontext current = nullptr;
  gpu::ensure_cuda_driver_ok(cuCtxGetCurrent(&current), "compiled image owner context");
  if (current == nullptr)
    throw std::logic_error(
        "compiled image stream initialization requires the owning context to be current");
  if (impl_->initialized) {
    if (current != impl_->context)
      throw std::logic_error("compiled image stream cannot change owning CUDA context");
    return;
  }
  if (impl_->failure)
    std::rethrow_exception(impl_->failure);
  CUdevice device = -1;
  gpu::ensure_cuda_driver_ok(cuCtxGetDevice(&device), "compiled image owner device");
  if (device != impl_->config.device)
    throw std::logic_error("compiled image stream owning device mismatch");
  auto* parent = gpu::DeviceDmaSession::Application().Find(device);
  if (!parent)
    throw std::runtime_error("application has no source backing for the requested GPU");
  if (!parent->current_context()) {
    if (!selected)
      throw std::logic_error(
          "compiled image stream requires its isolated context for source import");
    impl_->imported = parent->ImportContext(*selected);
    parent = impl_->imported.get();
  }
  if (!parent->current_context())
    throw std::logic_error("compiled image source context differs");
  impl_->arena = parent;
  impl_->context = current;
  try {
    for (auto& slot : impl_->slots) {
      for (auto* event : {&slot->transfer, &slot->consumer})
        gpu::ensure_cuda_ok(
            cudaEventCreateWithFlags(event, cudaEventDisableTiming | cudaEventBlockingSync),
            "compiled image stream event allocation");
    }
    if (impl_->h2d())
      gpu::ensure_cuda_ok(
          gpu::cuda_stream_create_with_highest_priority(&impl_->copy, cudaStreamNonBlocking),
          "compiled image copy stream");
    for (const bool consumer : {false, true}) {
      if (consumer || impl_->h2d())
        impl_->completions[consumer].worker =
            std::thread([this, consumer] { impl_->complete_loop(consumer); });
      else
        impl_->completions[consumer].started = true;
    }
    {
      std::unique_lock lock(impl_->mutex);
      impl_->changed.wait(lock, [&] {
        return std::ranges::all_of(impl_->completions, &Impl::CompletionQueue::started) ||
               impl_->failure;
      });
      if (impl_->failure)
        std::rethrow_exception(impl_->failure);
    }
    impl_->initialized = true;
  } catch (...) {
    std::lock_guard lock(impl_->mutex);
    if (!impl_->failure)
      impl_->failure = std::current_exception();
    throw;
  }
}

CompiledImageStream::~CompiledImageStream() {
  try {
    close();
  } catch (...) {
    const auto failure = std::current_exception();
    retention_->state = std::move(impl_);
    try {
      if (mmltk::common::logging::enabled(spdlog::level::critical)) {
        mmltk::common::logging::critical([&](spdlog::logger& log) {
          try {
            std::rethrow_exception(failure);
          } catch (const std::exception& error) {
            log.critical("compiled image stream retained unsafe CUDA resources on device {}: {}",
                         retention_->state->config.device, error.what());
          } catch (...) {
            log.critical(
                "compiled image stream retained unsafe CUDA resources after an unknown failure");
          }
        });
        return;
      }
    } catch (...) {
    }
    mmltk::common::io::write_all_noexcept(
        STDERR_FILENO, "fatal: compiled image stream retained unsafe CUDA resources\n");
  }
}

void CompiledImageStream::stop_workers() {
  {
    std::lock_guard lock(impl_->mutex);
    impl_->stopping = true;
  }
  cancel_reads();
  if (impl_->files)
    impl_->files->cancel();
  if (impl_->pool) {
    // Shared pools retain unrelated work. A private pool also settles external
    // catalog tasks before its final owner releases the workers.
    std::exception_ptr failure;
    try {
      wait_reads();
    } catch (...) {
      failure = std::current_exception();
    }
    if (impl_->files) {
      impl_->files->join();
      impl_->files.reset();
    }
    impl_->pool.reset();
    impl_->config.reader_pool.reset();
    if (failure) {
      std::lock_guard lock(impl_->mutex);
      if (!impl_->failure)
        impl_->failure = failure;
    }
  }
  // A read already in its upload path can still record a transfer. Keep both
  // completion workers alive until the last read has delivered its callbacks.
  {
    std::lock_guard lock(impl_->mutex);
    impl_->reads_drained = true;
  }
  impl_->changed.notify_all();
  for (auto& queue : impl_->completions)
    if (queue.worker.joinable())
      queue.worker.join();
}

void CompiledImageStream::close() {
  stop_workers();
  if (impl_->context == nullptr)
    return;
  on_context(impl_->context, [&] {
    if (impl_->completion_failed)
      std::rethrow_exception(impl_->failure);
    impl_->settle_unfenced();
    if (impl_->copy)
      gpu::ensure_cuda_ok(impl_->config.settle(impl_->copy),
                          "compiled image stream destruction settlement");
    gpu::ensure_cuda_ok(static_cast<cudaError_t>(reset_storage()),
                        "compiled image storage destruction");
    for (auto& slot : impl_->slots) {
      for (auto* event : {&slot->transfer, &slot->consumer}) {
        if (*event) {
          gpu::ensure_cuda_ok(cudaEventDestroy(*event), "compiled image event destruction");
          *event = nullptr;
        }
      }
    }
    if (impl_->copy) {
      gpu::ensure_cuda_ok(cudaStreamDestroy(impl_->copy), "compiled image stream destruction");
      impl_->copy = nullptr;
    }
  });
  for (auto& slot : impl_->slots)
    slot->reader.reset();
  impl_->selected.reset();
  impl_->admitted_dataset = nullptr;
  impl_->admitted_generation.reset();
  impl_->imported.reset();
  impl_->arena = nullptr;
  impl_->context = nullptr;
  impl_->initialized = false;
}

void CompiledImageStream::prepare_host(const std::size_t index, const std::size_t bytes) {
  std::lock_guard lock(impl_->mutex);
  // CLEANUP-IGNORE: The slot lookup and failure propagation precede independent host-pixel and label-read storage admission.
  auto& slot = *impl_->slots.at(index);
  if (impl_->failure)
    std::rethrow_exception(impl_->failure);
  if (slot.borrowed())
    throw std::logic_error("compiled image host storage is still borrowed");
  on_context(impl_->context, [&] {
    impl_->prepare_storage(StorageKind::HostImages, index, slot.host,
                           [&] { slot.host.ensure_bytes(bytes); });
  });
}

void CompiledImageStream::prepare_reads(std::size_t index, std::size_t count,
                                        std::optional<std::size_t> max_label_bytes) {
  const std::lock_guard lock(impl_->mutex);
  // CLEANUP-IGNORE: The slot lookup and failure propagation precede independent host-pixel and label-read storage admission.
  auto& slot = *impl_->slots.at(index);
  if (impl_->failure)
    std::rethrow_exception(impl_->failure);
  if (slot.borrowed())
    throw std::logic_error("compiled read storage is still borrowed");
  if (max_label_bytes && *max_label_bytes % sizeof(RLEPair))
    throw std::invalid_argument("invalid prepared maximum label size");
  if (max_label_bytes || !slot.annotations.empty()) {
    count = std::max(count, slot.annotations.size());
    const auto pitch = std::max(slot.label_pitch, max_label_bytes.value_or(0));
    const auto bytes =
        mmltk::common::math::checked_multiply(count, pitch, "compiled batch labels overflow");
    if (bytes)
      on_context(impl_->context, [&] {
        impl_->prepare_storage(StorageKind::Labels, index, slot.labels,
                               [&] { slot.labels.ensure_bytes(bytes); });
      });
    impl_->prepare_storage(StorageKind::AnnotationViews, index, slot.annotations,
                           [&] { slot.annotations.resize(count); });
    slot.label_pitch = pitch;
  }
  impl_->prepare_storage(StorageKind::ReadDescriptors, index, slot.reads,
                         [&] { slot.reads.reserve(count); });
}

const CompiledImageStream::Buffer& CompiledImageStream::label_storage(std::size_t index) const {
  return impl_->slots.at(index)->labels;
}

std::span<const ImageAnnotations> CompiledImageStream::annotations(std::size_t index) const {
  const auto& slot = *impl_->slots.at(index);
  if (slot.annotations.empty() ||
      (slot.ranged && slot.reader->actual() == SourceTransfer::DmaRequired))
    return {};
  return {slot.annotations.data(), slot.reads.size()};
}

void CompiledImageStream::prepare_images(std::size_t index, std::size_t bytes) {
  if (!impl_->config.grouped_reads &&
      (!impl_->selected || impl_->selected->actual() != SourceTransfer::DmaRequired))
    prepare_host(index, bytes);
  prepare_device(index, bytes);
}

void CompiledImageStream::prepare_metadata(std::size_t index, std::size_t bytes) {
  auto& slot = *impl_->slots.at(index);
  std::lock_guard lock(impl_->mutex);
  if (slot.borrowed())
    throw std::logic_error("compiled image metadata is still borrowed");
  on_context(impl_->context, [&] {
    impl_->prepare_storage(StorageKind::Metadata, index, slot.metadata,
                           [&] { slot.metadata.ensure_bytes(bytes); });
  });
}

const CompiledImageStream::Buffer& CompiledImageStream::metadata_storage(std::size_t index) {
  return impl_->slots.at(index)->metadata;
}

void CompiledImageStream::prepare_device(const std::size_t index, const std::size_t bytes) {
  auto& buffer = *impl_->devices.at(index);
  {
    std::lock_guard lock(impl_->mutex);
    if (impl_->failure)
      std::rethrow_exception(impl_->failure);
  }
  if (bytes <= buffer.capacity_bytes())
    return;
  {
    std::lock_guard lock(impl_->mutex);
    const auto& slot = *impl_->slots.at(index);
    if (slot.borrowed())
      throw std::logic_error("compiled image device storage is still borrowed");
  }
  on_context(impl_->context, [&] {
    // Slots have independent storage. Growing this idle slot does not
    // settle unrelated reads or GPU consumers.
    try {
      impl_->prepare_storage(StorageKind::DeviceImages, index, buffer,
                             [&] { buffer.ensure_bytes(bytes); });
    } catch (const std::exception& error) {
      if (gpu::find_image_failure<gpu::GdrTransportUnavailable>(std::current_exception()))
        throw;
      throw std::runtime_error(
          "compiled image loading on CUDA device " + std::to_string(impl_->config.device) +
          (impl_->h2d() ? " using H2D: " : " requires GDRCopy (omit --gdrcopy for H2D): ") +
          error.what());
    }
  });
}

std::span<const std::byte> CompiledImageStream::host_images(const std::size_t index) {
  if (!wait_read(index))
    throw std::runtime_error("CPU image view requested for a cancelled read");
  auto& slot = *impl_->slots.at(index);
  std::size_t bytes = 0;
  for (const auto& read : slot.reads)
    bytes = std::max(bytes, read.destination_offset + slot.source->header().image_stride);
  bool materialize = false;
  {
    const std::lock_guard lock(impl_->mutex);
    if ((slot.ranged || !impl_->h2d()) && !slot.host_materialized) {
      if (bytes > slot.host.capacity_bytes())
        throw std::logic_error("CPU image storage was not prepared");
      if (slot.reading)
        throw std::logic_error("CPU image materialization already active");
      slot.reading = true;
      ++slot.read_callbacks;
      materialize = true;
    }
  }
  if (materialize) {
    std::exception_ptr failure;
    bool complete = false;
    try {
      // The caller can hold its loader lease lock. Never wait behind a reader
      // callback that needs that lock, or depend on a pool detached during stop.
      mmltk::common::system::ScopedExecutionPolicy policy(*slot.host_policy);
      // Explicit prefault already completed before this slot was published.
      // CPU demand remains valid after reader stop and uses no service queue.
      complete = slot.source->read_images(
          slot.reads, {static_cast<std::byte*>(slot.host.data()), bytes}, slot.cancelled);
      policy.Restore();
    } catch (...) {
      failure = std::current_exception();
    }
    {
      const std::lock_guard lock(impl_->mutex);
      slot.host_materialized = complete && !failure;
      slot.read_failure = failure;
      slot.reading = false;
      --slot.read_callbacks;
      impl_->changed.notify_all();
    }
    if (failure)
      std::rethrow_exception(failure);
    if (!complete)
      throw std::runtime_error("CPU image view read cancelled");
  }
  return {static_cast<const std::byte*>(slot.host.data()), bytes};
}

const CompiledImageStream::Buffer& CompiledImageStream::host_storage(const std::size_t slot) const {
  return impl_->slots.at(slot)->host;
}

const CompiledImageStream::Buffer& CompiledImageStream::device_storage(
    const std::size_t index) const {
  return *impl_->devices.at(index);
}

mmltk::common::concurrency::WorkerPool& CompiledImageStream::workers() noexcept {
  return *impl_->pool;
}

void CompiledImageStream::submit(const std::size_t index, const CompiledDataset& source,
                                 const std::span<const CompiledImageRead> reads,
                                 const ReadObserver observer, const CompletionObserver transfer,
                                 std::stop_token stop) {
  auto& slot = *impl_->slots.at(index);
  const auto stride = static_cast<std::size_t>(source.header().image_stride);
  auto& reader = admit(source, stop);
  const auto direct = reader.actual() == SourceTransfer::DmaRequired;
  const auto capacity = device_storage(index).capacity_bytes();
  if (stride == 0 || reads.size() > capacity / stride)
    throw std::out_of_range("compiled image read list exceeds slot capacity");
  {
    if (reads.size() * stride > device_storage(index).capacity_bytes())
      throw std::out_of_range("compiled image batch exceeds device storage");
    for (std::size_t image = 0; image < reads.size(); ++image)
      if (reads[image].destination_offset != image * stride)
        throw std::invalid_argument(
            "compiled image batch upload requires packed image destinations");
  }
  {
    std::lock_guard lock(impl_->mutex);
    if (impl_->failure)
      std::rethrow_exception(impl_->failure);
    if (!impl_->initialized)
      throw std::logic_error("compiled image stream must bind its context before submitting reads");
    if (slot.borrowed() || impl_->stopping)
      throw std::logic_error("compiled image slot is still in use");
    if (reads.size() > slot.reads.capacity() ||
        (!slot.annotations.empty() && reads.size() > slot.annotations.size()))
      throw std::out_of_range("compiled read descriptors were not prepared");
    if (!slot.annotations.empty() && source.header().max_label_bytes > slot.label_pitch)
      throw std::out_of_range("compiled labels exceed prepared maximum");
    auto& buffer = *impl_->devices[index];
    buffer.retire();
    slot.reader = impl_->selected;
    slot.unused = false;
    slot.demand = stop.stop_possible() ? stop : impl_->config.stop;
    const auto bytes = reads.size() * stride;
    slot.ranged = direct || impl_->config.grouped_reads ||
                  (impl_->h2d() && slot.host.capacity_bytes() < bytes) ||
                  !buffer.begin_write(*impl_->arena, bytes);
    if (direct && (!slot.stop.stop_possible() || slot.stop.stop_requested()))
      slot.stop = std::stop_source{};
    slot.reads.assign(reads.begin(), reads.end());
    slot.cancelled.store(false, std::memory_order_release);
    slot.reading = true;
    slot.stage = Impl::ReadStage::Preparing;
    slot.dispatched = true;
    ++slot.read_callbacks;
    slot.read = false;
    slot.host_materialized = false;
    slot.read_failure = {};
    slot.source = &source;
    slot.observer = observer;
    slot.transfer_observer = transfer;
    ++impl_->read_workers;
  }
  try {
    impl_->pool->enqueue_borrowed(slot.dispatch);
  } catch (...) {
    std::lock_guard lock(impl_->mutex);
    slot.reading = false;
    slot.stage = Impl::ReadStage::Idle;
    slot.dispatched = false;
    --slot.read_callbacks;
    --impl_->read_workers;
    slot.unused = true;
    try {
      impl_->retire_if_unused(slot);
    } catch (...) {
      impl_->physical_failure(std::current_exception());
    }
    impl_->changed.notify_all();
    throw;
  }
}

void CompiledImageStream::read_slot(const std::size_t index) noexcept {
  auto& current = *impl_->slots[index];
  const auto& source = *current.source;
  observe_read([&](auto& log) {
    log.debug("event=compiled.stream.read stream={} slot={} source={} images={} h2d={} prefault={}",
              reinterpret_cast<std::uintptr_t>(impl_.get()), index, source.path().string(),
              current.reads.size(), impl_->h2d(), impl_->config.prefault);
  });
  try {
    if (!current.cancelled.load(std::memory_order_acquire) &&
        (!current.observer.before || current.observer.before(current.observer.context, index))) {
      if (current.ranged && current.reader->actual() == SourceTransfer::DmaRequired) {
        std::array<TensorDraw, CompiledSourceReader::capacity> prefetch{};
        const auto count = std::min(prefetch.size(), current.reads.size());
        for (unsigned i = 0; i < count; ++i)
          prefetch[i] = {current.reads[i].index, tensor::Payload::Image};
        std::stop_callback cancel(current.demand, [&] { current.stop.request_stop(); });
        current.reader->prefetch(std::span(prefetch).first(count), current.stop.get_token());
      } else {
        // All physical order and range metadata are ready before touching labels.
        const auto pixel_offset = [&](const CompiledImageRead& read) {
          return source.pixel_offset(read.index);
        };
        if (!std::ranges::is_sorted(current.reads, {}, pixel_offset))
          std::ranges::sort(current.reads, {}, pixel_offset);
        const auto labels =
            current.annotations.empty() ? std::optional<std::size_t>{} : current.label_pitch;
        current.cursor = source.used_ranges(current.reads, labels);
        current.preparation = source.used_ranges(current.reads, labels, true);
        auto advice = current.preparation;
        {
          mmltk::common::logging::ScopedProfile profile{"compiled.stream.advice"};
          while (!current.cancelled.load(std::memory_order_acquire)) {
            const auto range = advice.next();
            if (!range)
              break;
            operate_range(index, ReadOperation::Advice, *range);
          }
        }
      }
    } else
      current.cancelled.store(true, std::memory_order_release);
  } catch (const ReadCancelled&) {
    if (!current.cancelled.load() && !current.demand.stop_requested())
      current.read_failure = std::current_exception();
    current.cancelled.store(true, std::memory_order_release);
  } catch (...) {
    current.read_failure = std::current_exception();
  }
  {
    const std::lock_guard lock(impl_->mutex);
    current.dispatched = false;
    current.stage = (current.ranged && current.reader->actual() == SourceTransfer::DmaRequired) ||
                            current.read_failure ||
                            current.cancelled.load(std::memory_order_acquire)
                        ? Impl::ReadStage::Finishing
                    : impl_->files ? Impl::ReadStage::PrefaultWaiting
                                   : Impl::ReadStage::Gathering;
  }
  dispatch_reads();
  read_worker_returned();
}

void CompiledImageStream::prefault_returned(std::size_t index) noexcept {
  {
    const std::lock_guard lock(impl_->mutex);
    auto& slot = *impl_->slots[index];
    slot.stage = slot.read_failure || slot.cancelled.load(std::memory_order_acquire)
                     ? Impl::ReadStage::Finishing
                 : slot.preparation.empty() ? Impl::ReadStage::Gathering
                                            : Impl::ReadStage::PrefaultWaiting;
  }
  // Actual capacity is free now. Both this continuation and any previously
  // full request stay armed under the same mutex as their admission attempt.
  dispatch_reads();
  read_worker_returned();
}

void CompiledImageStream::dispatch_reads() noexcept {
  for (;;) {
    std::optional<std::size_t> finish;
    {
      const std::lock_guard lock(impl_->mutex);
      for (std::size_t turn = 0; turn < impl_->slots.size(); ++turn) {
        const auto index = (impl_->next_slot + turn) % impl_->slots.size();
        auto& slot = *impl_->slots[index];
        if (slot.dispatched || slot.stage == Impl::ReadStage::Idle ||
            slot.stage == Impl::ReadStage::Preparing ||
            slot.stage == Impl::ReadStage::PrefaultRunning ||
            slot.stage == Impl::ReadStage::PrefaultReturning)
          continue;
        try {
          if (slot.read_failure || slot.cancelled.load(std::memory_order_acquire)) {
            if (slot.gathers)
              continue;
            slot.stage = Impl::ReadStage::Finishing;
          }
          if (slot.stage == Impl::ReadStage::PrefaultWaiting) {
            auto accepted = impl_->files->try_submit(
                {.context = &slot,
                 .call =
                     [](void* context) {
                       auto& current = *static_cast<Impl::Slot*>(context);
                       mmltk::common::logging::ScopedProfile profile{"compiled.stream.prefault"};
                       std::size_t remaining = CompiledDataset::read_chunk_bytes;
                       while (remaining && !current.cancelled.load(std::memory_order_acquire)) {
                         const auto range = current.preparation.next(remaining);
                         if (!range)
                           break;
                         current.owner->operate_range(current.index, ReadOperation::Prefault,
                                                      *range);
                         remaining -= range->bytes;
                       }
                     },
                 .completed =
                     [current = &slot](std::exception_ptr error) {
                       const std::lock_guard completion(current->owner->impl_->mutex);
                       if (error && !current->cancelled.load(std::memory_order_acquire))
                         current->read_failure = error;
                       current->stage = Impl::ReadStage::PrefaultReturning;
                     }});
            if (accepted) {
              slot.stage = Impl::ReadStage::PrefaultRunning;
              ++impl_->read_workers;
            }
            // Full leaves the same cursor/request waiting for capacity return.
            continue;
          }
          if (slot.stage == Impl::ReadStage::Gathering) {
            if (!impl_->h2d() && slot.gathers)
              continue;
            for (auto& task : impl_->tasks) {
              if (slot.cursor.empty())
                break;
              if (task->active)
                continue;
              task->cursor = slot.cursor;
              task->bytes = 0;
              while (task->bytes < CompiledDataset::read_chunk_bytes) {
                const auto range =
                    slot.cursor.next(CompiledDataset::read_chunk_bytes - task->bytes);
                if (!range)
                  break;
                task->bytes += range->bytes;
              }
              task->slot = index;
              impl_->pool->enqueue_borrowed(task->dispatch);
              task->active = true;
              ++slot.gathers;
              ++impl_->read_workers;
              if (!impl_->h2d())
                break;
            }
            if (slot.gathers || !slot.cursor.empty())
              continue;
            slot.stage = Impl::ReadStage::Finishing;
          }
        } catch (...) {
          if (!slot.read_failure)
            slot.read_failure = std::current_exception();
          if (slot.gathers)
            continue;
          slot.stage = Impl::ReadStage::Finishing;
        }
        if (slot.stage == Impl::ReadStage::Finishing && !finish) {
          slot.dispatched = true;
          finish = index;
        }
      }
      if (finish)
        impl_->next_slot = (*finish + 1) % impl_->slots.size();
    }
    if (!finish)
      return;
    finish_read(*finish);
  }
}

void CompiledImageStream::gather_chunk(const std::size_t index) noexcept {
  auto& task = *impl_->tasks[index];
  auto& slot = *impl_->slots[task.slot];
  std::exception_ptr failure;
  try {
    mmltk::common::logging::ScopedProfile profile{"compiled.stream.gather"};
    const auto gather = [&] {
      auto remaining = task.bytes;
      while (remaining && !slot.cancelled.load(std::memory_order_acquire)) {
        const auto range = task.cursor.next(remaining);
        if (!range)
          throw std::logic_error("compiled gather cursor ended before its prepared chunk");
        operate_range(task.slot, ReadOperation::Gather, *range);
        remaining -= range->bytes;
      }
    };
    if (impl_->h2d())
      gather();
    else
      on_context(impl_->context, gather);
  } catch (...) {
    failure = std::current_exception();
  }
  {
    const std::lock_guard lock(impl_->mutex);
    if (failure && !slot.read_failure)
      slot.read_failure = failure;
    --slot.gathers;
    task.active = false;
    // Yield to a peer slot before assigning this same prepared record again.
    impl_->next_slot = (task.slot + 1) % impl_->slots.size();
  }
  dispatch_reads();
  read_worker_returned();
}

void CompiledImageStream::operate_range(std::size_t index, ReadOperation operation,
                                        const CompiledDataset::UsedRange& range) {
  auto& slot = *impl_->slots[index];
  if (slot.observer.range)
    slot.observer.range(slot.observer.context, index, operation, range);
  if (operation == ReadOperation::Gather) {
    auto& destination = range.section == CompiledDataset::ReadSection::Labels ? slot.labels
                        : impl_->h2d() ? slot.host
                                       : *impl_->devices[index];
    const bool mapped = range.section == CompiledDataset::ReadSection::Pixels && !impl_->h2d();
    if (slot.ranged && range.section == CompiledDataset::ReadSection::Pixels) {
      slot.source->prepare_range(range, false);
      return;
    }
    /// Select a memory view or a mapped device writer as the range destination.
    using Destination = CompiledDataset::ImageDestination;
    const auto output =
        mapped
            ? Destination{&destination, destination.capacity_bytes(),
                          [](void* context, std::size_t offset, std::span<const std::byte> bytes) {
                            static_cast<Buffer*>(context)->write(offset, bytes);
                          }}
            : Destination::memory(
                  {static_cast<std::byte*>(destination.data()), destination.capacity_bytes()});
    slot.source->gather_range(range, output);
    if (mapped)
      slot.reader->observe_host_ingress(range.bytes);
    mmltk::common::logging::profile_add_value(range.section == CompiledDataset::ReadSection::Labels
                                                  ? "compiled.stream.labels.bytes"
                                                  : "compiled.stream.pixels.bytes",
                                              range.bytes);
  } else
    slot.source->prepare_range(range, operation == ReadOperation::Prefault);
  observe_read([&](auto& log) {
    log.debug(
        "event=compiled.stream.range stream={} slot={} operation={} section={} source={} "
        "destination={} bytes={}",
        reinterpret_cast<std::uintptr_t>(impl_.get()), index,
        operation == ReadOperation::Advice     ? "advice"
        : operation == ReadOperation::Prefault ? "prefault"
                                               : "gather",
        range.section == CompiledDataset::ReadSection::Labels ? "labels" : "pixels",
        range.source_offset, range.destination_offset, range.bytes);
  });
}

void CompiledImageStream::read_worker_returned() noexcept {
  const std::lock_guard lock(impl_->mutex);
  --impl_->read_workers;
  // The final borrowed invocation makes no owner access after this boundary.
  impl_->changed.notify_all();
}

void CompiledImageStream::finish_read(const std::size_t index) noexcept {
  auto& current = *impl_->slots[index];
  const auto observer = current.observer;
  const auto transfer = current.transfer_observer;
  auto failure = current.read_failure;
  bool read = !failure && !current.cancelled.load(std::memory_order_acquire);
  bool transfer_submitted = false;
  try {
    if (read && current.reader->actual() != SourceTransfer::DmaRequired &&
        !current.annotations.empty()) {
      // The versioned joint section is interpreted only after every gather has
      // returned. Views borrow this slot until its ordinary consumer settlement.
      const auto& source = *current.source;
      for (const auto& request : current.reads) {
        const auto& entry = source.image_entry(request.index);
        const auto position = request.destination_offset / source.header().image_stride;
        auto* destination = static_cast<std::byte*>(current.labels.data());
        if (entry.label_bytes)
          destination += position * current.label_pitch;
        current.annotations[position] =
            annotation_view(entry, {destination, entry.label_bytes}, source.class_catalog().get());
      }
    }
    if (read && !current.ranged && impl_->h2d())
      on_context(impl_->context, [&] {
        const std::lock_guard submission(impl_->submission);
        upload(index, current.reads.size() * current.source->header().image_stride, impl_->copy);
        impl_->enqueue(index, false, impl_->copy, transfer);
        transfer_submitted = true;
      });
  } catch (...) {
    failure = std::current_exception();
  }
  observe_read([&](auto& log) {
    log.debug("event=compiled.stream.read_complete stream={} slot={} read={} failed={} uploaded={}",
              reinterpret_cast<std::uintptr_t>(impl_.get()), index, read, bool(failure),
              transfer_submitted);
  });
  {
    const std::lock_guard lock(impl_->mutex);
    if (!read || failure) {
      current.unused = true;
      try {
        impl_->retire_if_unused(current);
      } catch (...) {
        if (!failure)
          failure = std::current_exception();
        impl_->physical_failure(failure);
      }
    }
    current.read = read;
    current.read_failure = failure;
    current.reading = false;
    current.stage = Impl::ReadStage::Idle;
    current.dispatched = false;
  }
  impl_->changed.notify_all();
  if (failure && !transfer_submitted) {
    try {
      on_context(impl_->context, [&] { impl_->settle_unfenced(current); });
    } catch (...) {
      std::lock_guard lock(impl_->mutex);
      impl_->physical_failure(failure);
    }
  }
  if (!transfer_submitted && transfer.complete)
    transfer.complete(transfer.context, index, failure);
  if (observer.complete)
    observer.complete(observer.context, index, failure, read);
  {
    const std::lock_guard lock(impl_->mutex);
    --current.read_callbacks;
    impl_->changed.notify_all();
  }
}

void CompiledImageStream::cancel_reads() noexcept {
  cancel_range(0, impl_->slots.size());
}

void CompiledImageStream::cancel_read(const std::size_t index) noexcept {
  cancel_range(index, index + 1);
}

void CompiledImageStream::cancel_range(std::size_t first, std::size_t end) noexcept {
  {
    const std::lock_guard lock(impl_->mutex);
    for (; first < end; ++first) {
      auto& slot = *impl_->slots[first];
      if (!slot.reading)
        continue;
      slot.cancelled.store(true, std::memory_order_release);
      slot.stop.request_stop();
    }
  }
  impl_->changed.notify_all();
  dispatch_reads();
}

void CompiledImageStream::wait_reads() {
  if (impl_->pool && impl_->private_pool) {
    impl_->pool->wait_idle();
  }
  std::unique_lock lock(impl_->mutex);
  impl_->changed.wait(lock, [&] {
    return impl_->read_workers == 0 && std::ranges::all_of(impl_->slots, [](const auto& slot) {
             return !slot->reading && slot->read_callbacks == 0;
           });
  });
}

bool CompiledImageStream::wait_read(const std::size_t index) {
  std::unique_lock lock(impl_->mutex);
  const auto& slot = *impl_->slots.at(index);
  impl_->changed.wait(lock, [&] { return !slot.reading; });
  if (slot.read_failure)
    std::rethrow_exception(slot.read_failure);
  return slot.read;
}

void CompiledImageStream::upload(const std::size_t slot, const std::size_t bytes, void* stream) {
  const auto& device = device_storage(slot);
  const auto& host = host_storage(slot);
  if (bytes > device.capacity_bytes() || bytes > host.capacity_bytes())
    throw std::out_of_range("compiled image upload exceeds slot storage");
  {
    std::lock_guard lock(impl_->mutex);
    auto& physical = *impl_->slots.at(slot);
    if (physical.unfenced && physical.unfenced_stream != reinterpret_cast<cudaStream_t>(stream))
      throw std::logic_error("compiled image uploads require one transfer boundary");
    physical.unfenced = true;
    physical.unfenced_stream = reinterpret_cast<cudaStream_t>(stream);
  }
  mmltk::common::logging::profile_add_value("compiled.stream.h2d.bytes", bytes);
  mmltk::common::logging::profile_add_value("compiled.stream.h2d.submissions", 1U);
  gpu::ensure_cuda_ok(cudaMemcpyAsync(device.data(), host.data(), bytes, cudaMemcpyHostToDevice,
                                      reinterpret_cast<cudaStream_t>(stream)),
                      "compiled image upload");
  impl_->slots[slot]->reader->observe_host_ingress(bytes);
  observe_read([&](auto& log) {
    log.debug("event=compiled.stream.upload stream={} slot={} bytes={}",
              reinterpret_cast<std::uintptr_t>(impl_.get()), slot, bytes);
  });
}

bool CompiledImageStream::needs_transfer_event(const std::size_t slot) {
  if (!ranges(slot) && impl_->h2d())
    return true;
  (void)wait_read(slot);
  return false;
}

void CompiledImageStream::wait_transfer(const std::size_t slot) {
  if (!needs_transfer_event(slot))
    return;
  on_context(impl_->context, [&] {
    gpu::ensure_cuda_ok(cudaEventSynchronize(impl_->slots.at(slot)->transfer),
                        "compiled image transfer wait");
  });
}

void CompiledImageStream::handoff(const std::size_t slot, void* stream) {
  if (!needs_transfer_event(slot))
    return;
  on_context(impl_->context, [&] {
    gpu::ensure_cuda_ok(cudaStreamWaitEvent(reinterpret_cast<cudaStream_t>(stream),
                                            impl_->slots.at(slot)->transfer, 0),
                        "compiled image consumer handoff");
  });
}

void CompiledImageStream::release(const std::size_t slot, void* stream,
                                  CompletionObserver observer) {
  on_context(impl_->context,
             [&] { impl_->enqueue(slot, true, reinterpret_cast<cudaStream_t>(stream), observer); });
}

void CompiledImageStream::wait_consumers() {
  std::unique_lock lock(impl_->mutex);
  impl_->changed.wait(lock, [&] { return impl_->completions[1].idle(); });
  if (impl_->failure)
    std::rethrow_exception(impl_->failure);
}

void CompiledImageStream::synchronize(const std::size_t index) {
  auto& slot = *impl_->slots.at(index);
  {
    std::unique_lock lock(impl_->mutex);
    impl_->changed.wait(
        lock, [&] { return !slot.reading && slot.read_callbacks == 0U && slot.callbacks == 0U; });
    if (impl_->failure)
      std::rethrow_exception(impl_->failure);
  }
  if (impl_->context)
    on_context(impl_->context, [&] { impl_->settle_unfenced(slot); });
}

void CompiledImageStream::synchronize() {
  wait_reads();
  if (impl_->context)
    on_context(impl_->context, [&] { impl_->settle_unfenced(); });
  std::unique_lock lock(impl_->mutex);
  impl_->changed.wait(
      lock, [&] { return std::ranges::all_of(impl_->completions, &Impl::CompletionQueue::idle); });
  if (impl_->failure)
    std::rethrow_exception(impl_->failure);
}

std::weak_ptr<const void> CompiledImageStream::storage_custody() const noexcept {
  return impl_;
}

int CompiledImageStream::reset_storage() noexcept {
  if (impl_.use_count() != 1)
    return cudaErrorNotReady;
  {
    std::lock_guard lock(impl_->mutex);
    if (impl_->completion_failed)
      return cudaErrorUnknown;
    if (!std::ranges::all_of(impl_->completions, &Impl::CompletionQueue::idle) ||
        std::ranges::any_of(impl_->slots, [](const auto& slot) { return slot->borrowed(); }))
      return cudaErrorNotReady;
  }
  for (auto& slot : impl_->slots) {
    const auto labels_status = slot->labels.reset();
    if (labels_status != cudaSuccess)
      return labels_status;
    const auto metadata_status = slot->metadata.reset();
    if (metadata_status != cudaSuccess)
      return metadata_status;
    const auto status = slot->host.reset();
    if (status != cudaSuccess)
      return status;
  }
  for (auto& device : impl_->devices) {
    const auto status = device->reset();
    if (status != cudaSuccess)
      return status;
  }
  return cudaSuccess;
}

bool CompiledImageStream::owns_allocation() const noexcept {
  return std::ranges::any_of(impl_->slots,
                             [](const auto& slot) {
                               return slot->host.owns_allocation() ||
                                      slot->metadata.owns_allocation() ||
                                      slot->labels.owns_allocation();
                             }) ||
         std::ranges::any_of(impl_->devices,
                             [](const auto& device) { return device->owns_allocation(); });
}

bool CompiledImageStream::owns_resources() const noexcept {
  return owns_allocation() || impl_->copy != nullptr ||
         std::ranges::any_of(impl_->slots, [](const auto& slot) {
           return slot->transfer != nullptr || slot->consumer != nullptr;
         });
}
}  // namespace mmltk::backend::data
