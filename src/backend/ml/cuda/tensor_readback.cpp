#include "tensor_readback.h"
#include "numa_host_tensor.h"
#include <cuda.h>
#include <cuda_runtime_api.h>
#include "common/system/numa_memory.h"
#include "frameworks/gpu/cuda/device_execution.h"
#include "frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"

namespace mmltk::backend::ml::cuda {
/// Supplies device placement and terminal custody when readback cannot prove completion.
namespace gpu = mmltk::frameworks::gpu;
/// Supplies memory placement policy and page alignment for pinned readback.
namespace sys = mmltk::common::system;

namespace {
/// Add byte extents and throw on size overflow before reserving storage.
std::size_t add_bytes(std::size_t left, std::size_t right) {
  if (right > std::numeric_limits<std::size_t>::max() - left)
    throw std::overflow_error("tensor readback aggregate overflows");
  return left + right;
}

/// Validate unquantized strided CPU or CUDA input and compute its checked logical byte extent.
std::size_t tensor_bytes(const at::Tensor& tensor) {
  if (!tensor.defined() || tensor.layout() != at::kStrided || tensor.is_quantized() ||
      (!tensor.is_cpu() && !tensor.is_cuda()))
    throw std::invalid_argument("unsupported tensor readback storage");
  std::size_t elements = 1;
  for (const auto extent : tensor.sizes()) {
    if (extent < 0 || (extent && elements > std::numeric_limits<std::size_t>::max() /
                                                static_cast<std::size_t>(extent)))
      throw std::overflow_error("tensor readback shape overflows");
    elements *= static_cast<std::size_t>(extent);
  }
  const auto item = tensor.element_size();
  if (item && elements > std::numeric_limits<std::size_t>::max() / item)
    throw std::overflow_error("tensor readback byte extent overflows");
  return elements * item;
}

/// Throw a runtime error containing the operation and CUDA diagnostic on failure.
void check(cudaError_t status, const char* operation) {
  if (status != cudaSuccess)
    throw std::runtime_error(std::string(operation) + ": " + cudaGetErrorString(status));
}

/// Temporarily directs host allocations to the source device's local memory node.
class LocalMemory final {
public:
  /// Capture the previous memory policy before binding the selected NUMA node.
  explicit LocalMemory(int node) : previous_(sys::capture_memory_policy()) {
    sys::bind_memory_node(node);
  }

  /// Restore the original allocation policy and terminate if restoration fails.
  ~LocalMemory() noexcept {
    try {
      sys::restore_memory_policy(previous_);
    } catch (...) {
      std::terminate();
    }
  }

private:
  /// Preserves the calling thread's memory policy across local allocation.
  sys::MemoryPolicy previous_;
};

/// Owns the retained primary context and independent transfer resources for one source device.
struct SourceDevice final {
  /// Require the current primary context and allocate a nonblocking copy stream and dependency
  /// event.
  explicit SourceDevice(c10::DeviceIndex index)
      : device(index), stream(c10::cuda::getCurrentCUDAStream(index)), producer(stream) {
    c10::cuda::CUDAGuard guard(index);
    CUcontext current{};
    if (cuCtxGetCurrent(&current) != CUDA_SUCCESS ||
        cuDevicePrimaryCtxRetain(&context, index) != CUDA_SUCCESS)
      throw std::runtime_error("retain tensor readback context");
    try {
      if (current != context)
        throw std::invalid_argument("Torch tensor readback requires its owning primary context");
      numa_node =
          gpu::resolve_device_execution(index, sys::NumaTopology::Capture(),
                                        sys::bound_memory_node(sys::capture_memory_policy()))
              .placement.numa_node;
      check(cudaStreamCreateWithFlags(&owned_stream, cudaStreamNonBlocking),
            "create tensor readback stream");
      check(cudaEventCreateWithFlags(&producer_ready, cudaEventDisableTiming),
            "create tensor readback producer event");
      stream = c10::cuda::getStreamFromExternal(owned_stream, index);
    } catch (...) {
      release(false);
      throw;
    }
  }

  /// Attempt transfer cleanup under the retained primary context even when the last reader runs on
  /// another thread.
  ~SourceDevice() noexcept { release(true); }

  /// Optionally bind the original context before releasing device resources from another thread.
  void release(bool bind) noexcept {
    // Construction already holds the device guard. A final CPU reader can
    // instead release on another thread, so bind the exact retained context.
    if (!context || (bind && cuCtxPushCurrent(context) != CUDA_SUCCESS))
      return;
    scratch = at::Tensor{};
    if (producer_ready) {
      if (bind)
        (void)cuEventDestroy(producer_ready);
      else
        (void)cudaEventDestroy(producer_ready);
    }
    if (owned_stream) {
      if (bind)
        (void)cuStreamDestroy(owned_stream);
      else
        (void)cudaStreamDestroy(owned_stream);
    }
    if (bind) {
      CUcontext popped{};
      (void)cuCtxPopCurrent(&popped);
    }
    (void)cuDevicePrimaryCtxRelease(device);
    context = nullptr;
  }

  /// Identifies the Torch device responsible for source and scratch allocations.
  c10::DeviceIndex device;
  /// Wraps the owned copy stream for Torch operations.
  c10::cuda::CUDAStream stream;
  /// Captures the producing stream selected at reservation time.
  c10::cuda::CUDAStream producer;
  /// Owns the nonblocking CUDA stream that serializes packing and readback.
  cudaStream_t owned_stream = nullptr;
  /// Orders the first staged copy behind earlier producer work.
  cudaEvent_t producer_ready = nullptr;
  /// Retains the primary context until transfer resources can be destroyed safely.
  CUcontext context{};
  /// Reuses one device allocation for packing noncontiguous or transformed sources.
  at::Tensor scratch;
  /// Tracks available device packing capacity in bytes.
  std::size_t scratch_bytes = 0;
  /// Requires settlement beginning before the first potentially failing launch.
  bool pending = false;
  /// Records whether synchronization of the copy stream also covers the producer.
  bool producer_dependency = false;
  /// Selects local host memory placement for this device's pinned views.
  int numa_node = -1;
  /// Collects ordinal slots to reserve under one placement scope.
  std::vector<std::size_t> requested_slots;
  /// Holds the largest packing requirement for the current reservation in bytes.
  std::size_t requested_scratch = 0;
};

/// Tracks source, serialized view and reusable backing storage for one snapshot ordinal.
struct Slot final {
  /// Retains a detached source until readback and reader release finish.
  at::Tensor source;
  /// Exposes contiguous CPU data for serialization after synchronization.
  at::Tensor view;
  /// Owns an exact-size CPU copy when the producer may mutate the input.
  at::Tensor frozen_cpu;
  /// Keeps registered host pages available for GPU transfers across snapshots.
  std::unique_ptr<NumaHostTensor> host;
  /// Measures logical payload length independently of page rounding.
  std::size_t bytes = 0;
  /// Identifies the GPU associated with reusable host capacity.
  int device = -1;
  /// Requests a contiguous device copy before transferring transformed data.
  bool pack = false;
  /// Prevents duplicate submissions and replacement of a published view.
  bool staged = false;
  /// Distinguishes a frozen CPU snapshot from a borrowed source view.
  bool owns_cpu_view = false;
};

/// Groups all transfer resources for retention together when CUDA settlement fails.
struct SnapshotStorage final {
  /// Retains device context custody through destruction of pinned slots and packing tensors.
  std::vector<std::shared_ptr<SourceDevice>> devices;
  /// Reuses tensor storage by caller-assigned ordinal across boundaries.
  std::vector<Slot> slots;
};
}  // namespace

/// Coordinates snapshot admission, per-device submission and serializer lifetime checks.
struct TensorReadbackBuffers::Impl final {
  /// Reserves custody for the aggregate before submitting asynchronous work.
  gpu::ReservedCudaRetirement terminal;
  /// Shares all snapshot resources with terminal custody if transfers cannot be settled.
  std::shared_ptr<SnapshotStorage> storage = std::make_shared<SnapshotStorage>();
  /// Reuses the checked byte inventory computed before registering pages.
  std::vector<std::size_t> sizes;
  /// Requires an explicit snapshot boundary before reservation or staging.
  bool active = false;

  /// Reject new work once failed CUDA settlement has transferred storage ownership.
  void require_open() const {
    if (!storage || !terminal.owner.admission_open())
      throw std::runtime_error("tensor readback admission closed after failed CUDA settlement");
  }

  /// Find or lazily create the transfer resources for a source ordinal.
  SourceDevice& device(c10::DeviceIndex index) {
    for (auto& value : storage->devices)
      if (value->device == index)
        return *value;
    storage->devices.push_back(std::make_shared<SourceDevice>(index));
    return *storage->devices.back();
  }

  /// Check whether any device still requires synchronization.
  bool pending() const {
    return std::ranges::any_of(storage->devices,
                               [](const auto& device) { return device->pending; });
  }

  /// Settle all pending streams and retain the entire snapshot under terminal custody on failure.
  void complete() {
    require_open();
    cudaError_t failure = cudaSuccess;
    for (auto& device : storage->devices) {
      if (!device->pending)
        continue;
      try {
        c10::cuda::CUDAGuard guard(device->device);
        auto status = cudaSuccess;
        if (!device->producer_dependency)
          status = cudaStreamSynchronize(device->producer.stream());
        const auto copied = cudaStreamSynchronize(device->stream.stream());
        if (status == cudaSuccess)
          status = copied;
        if (status == cudaSuccess) {
          device->pending = false;
          device->producer_dependency = false;
        } else if (failure == cudaSuccess)
          failure = status;
      } catch (...) {
        if (failure == cudaSuccess)
          failure = cudaErrorUnknown;
      }
    }
    if (failure != cudaSuccess) {
      std::move(terminal.lease)
          .Install(gpu::TerminalCudaCustody::Share(std::move(storage)), failure);
      check(failure, "settle tensor readback");
    }
  }

  /// Complete transfers and reject reuse while a serializer still borrows owned views.
  void release() {
    complete();
    // Torch archives keep TensorImpl handles until their actual destruction.
    for (const auto& slot : storage->slots)
      if (slot.view.defined() &&
          (slot.owns_cpu_view ||
           (slot.host && slot.source.defined() && slot.source.is_cuda() && slot.bytes)) &&
          (slot.view.use_count() != (slot.owns_cpu_view ? 2 : 1) ||
           slot.view.storage().use_count() != 1))
        throw std::logic_error("tensor readback still has serializer readers");
    for (auto& slot : storage->slots) {
      slot.source = at::Tensor{};
      slot.view = at::Tensor{};
      slot.staged = false;
      slot.owns_cpu_view = false;
    }
    active = false;
  }

  /// Release a completed snapshot and its reserved pages, reporting failed physical release.
  void release_capacity() {
    release();
    for (auto& slot : storage->slots) {
      if (slot.host && slot.host->ReleaseSettled() != CUDA_SUCCESS)
        throw std::runtime_error("release settled tensor readback pages");
      slot.host.reset();
    }
    storage->slots.clear();
    storage->devices.clear();
  }
};

TensorReadbackBuffers::TensorReadbackBuffers() : impl_(std::make_unique<Impl>()) {
}

TensorReadbackBuffers::~TensorReadbackBuffers() noexcept {
  if (!impl_->storage)
    return;
  try {
    impl_->release_capacity();
  } catch (...) {
    // A serializer may still own a completed view. Its storage deleter retains
    // registered pages; only unproved DMA installs the complete aggregate.
  }
}

void TensorReadbackBuffers::Begin() {
  impl_->require_open();
  if (impl_->active)
    throw std::logic_error("tensor readback snapshot already active");
  impl_->active = true;
}

void TensorReadbackBuffers::Reserve(std::span<const at::Tensor> sources, std::size_t first_slot) {
  impl_->require_open();
  if (!impl_->active || impl_->pending())
    throw std::logic_error("reserve tensor readback before submitting the next boundary");
  const auto end = add_bytes(first_slot, sources.size());
  auto& slots = impl_->storage->slots;
  // Inventory and aggregate page bounds are checked before any registration.
  std::size_t total = capacity_bytes();
  impl_->sizes.resize(sources.size());
  for (std::size_t index = 0; index < sources.size(); ++index) {
    const auto bytes = tensor_bytes(sources[index]);
    impl_->sizes[index] = bytes;
    if (sources[index].is_cuda() && bytes) {
      const auto capacity = first_slot + index < slots.size() && slots[first_slot + index].host
                                ? slots[first_slot + index].host->capacity_bytes()
                                : 0;
      const auto rounded = sys::page_rounded_bytes(bytes);
      if (rounded > capacity)
        total = add_bytes(total, rounded - capacity);
    }
  }
  slots.resize(std::max(slots.size(), end));
  for (auto& device : impl_->storage->devices) {
    device->requested_slots.clear();
    device->requested_scratch = 0;
  }
  for (std::size_t index = 0; index < sources.size(); ++index) {
    auto& slot = slots[first_slot + index];
    if (slot.staged)
      throw std::logic_error("cannot replace staged tensor readback slot");
    slot.source = sources[index].detach();
    slot.bytes = impl_->sizes[index];
    if (!slot.source.is_cuda() || !slot.bytes)
      continue;
    auto& device = impl_->device(slot.source.get_device());
    device.requested_slots.push_back(first_slot + index);
    slot.pack = !slot.source.is_contiguous() || slot.source.is_conj() || slot.source.is_neg();
    if (slot.pack)
      device.requested_scratch = std::max(device.requested_scratch, slot.bytes);
  }
  for (const auto& device : impl_->storage->devices) {
    total = add_bytes(total, std::max(device->scratch_bytes, device->requested_scratch));
    if (device->requested_scratch >
        static_cast<std::size_t>(std::numeric_limits<std::int64_t>::max()))
      throw std::overflow_error("tensor packing scratch exceeds tensor extent");
  }
  // One placement/context scope and at most one scratch growth per device.
  for (auto& retained : impl_->storage->devices) {
    auto& device = *retained;
    if (device.requested_slots.empty())
      continue;
    device.producer = c10::cuda::getCurrentCUDAStream(device.device);
    c10::cuda::CUDAStreamGuard guard(device.stream);
    LocalMemory placement(device.numa_node);
    for (const auto index : device.requested_slots) {
      auto& slot = slots[index];
      if (slot.host && (slot.device != device.device || slot.bytes > slot.host->capacity_bytes())) {
        slot.view = at::Tensor{};
        if (slot.host->ReleaseSettled() != CUDA_SUCCESS)
          throw std::logic_error("tensor readback capacity still borrowed");
        slot.host.reset();
      }
      if (!slot.host)
        slot.host = std::make_unique<NumaHostTensor>(device.device, retained);
      slot.device = device.device;
      slot.view = slot.host->view(slot.source.sizes(), slot.source.scalar_type());
    }
    if (device.requested_scratch > device.scratch_bytes) {
      device.scratch = at::Tensor{};
      device.scratch_bytes = 0;
      device.scratch = at::empty(
          {static_cast<std::int64_t>(device.requested_scratch)},
          at::TensorOptions().device(at::Device(at::kCUDA, device.device)).dtype(at::kByte));
      device.scratch_bytes = device.requested_scratch;
    }
  }
}

at::Tensor TensorReadbackBuffers::Stage(std::size_t index) {
  impl_->require_open();
  if (!impl_->active || index >= impl_->storage->slots.size())
    throw std::out_of_range("tensor readback slot");
  auto& slot = impl_->storage->slots[index];
  if (slot.staged)
    return slot.view;
  if (!slot.source.defined())
    throw std::logic_error("tensor readback slot not reserved");
  if (!slot.source.is_cuda()) {
    slot.view = slot.source.resolve_conj().resolve_neg().contiguous();
  } else if (!slot.bytes) {
    slot.view = at::empty(slot.source.sizes(), slot.source.options().device(at::kCPU));
  } else {
    auto& device = impl_->device(slot.source.get_device());
    c10::cuda::CUDAStreamGuard guard(device.stream);
    // Mark before the first operation, including a packing launch that may fail.
    const bool first = !device.pending;
    device.pending = true;
    try {
      if (first) {
        check(cudaEventRecord(device.producer_ready, device.producer.stream()),
              "record tensor readback producer");
        check(cudaStreamWaitEvent(device.stream.stream(), device.producer_ready, 0),
              "join tensor readback producer");
        device.producer_dependency = true;
      }
      at::Tensor packed;
      const void* source = slot.source.const_data_ptr();
      if (slot.pack) {
        packed = at::from_blob(device.scratch.mutable_data_ptr(), slot.source.sizes(),
                               slot.source.options());
        packed.copy_(slot.source);
        source = packed.const_data_ptr();
      }
      check(cudaMemcpyAsync(slot.view.mutable_data_ptr(), source, slot.bytes,
                            cudaMemcpyDeviceToHost, device.stream.stream()),
            "submit tensor readback");
    } catch (...) {
      const auto failure = std::current_exception();
      try {
        impl_->complete();
      } catch (...) {
      }
      std::rethrow_exception(failure);
    }
  }
  slot.staged = true;
  return slot.view;
}

void TensorReadbackBuffers::Freeze() {
  impl_->require_open();
  if (!impl_->active)
    throw std::logic_error("freeze requires an active tensor readback snapshot");
  for (std::size_t index = 0; index < impl_->storage->slots.size(); ++index) {
    auto& slot = impl_->storage->slots[index];
    if (!slot.source.defined())
      continue;
    if (slot.source.is_cpu() && !slot.owns_cpu_view) {
      if (slot.staged)
        throw std::logic_error("cannot freeze a borrowed CPU serializer view");
      // Archives serialize the backing storage, so retain an exact CPU extent.
      // Equal-size boundaries reuse it without an additional allocation or copy.
      if (!slot.frozen_cpu.defined() ||
          slot.frozen_cpu.scalar_type() != slot.source.scalar_type() ||
          slot.frozen_cpu.nbytes() != slot.bytes)
        slot.frozen_cpu = at::empty(slot.source.sizes(), slot.source.options());
      else
        slot.frozen_cpu.resize_(slot.source.sizes());
      slot.frozen_cpu.copy_(slot.source);
      slot.view = slot.frozen_cpu;
      slot.owns_cpu_view = true;
      slot.staged = true;
    }
    (void)Stage(index);
  }
  Complete();
}

void TensorReadbackBuffers::Complete() {
  impl_->complete();
}

void TensorReadbackBuffers::Release() {
  impl_->release();
}

void TensorReadbackBuffers::ReleaseSettled() {
  impl_->release_capacity();
}

bool TensorReadbackBuffers::admission_open() const noexcept {
  return impl_->terminal.owner.admission_open();
}

std::size_t TensorReadbackBuffers::capacity_bytes() const noexcept {
  if (!impl_->storage)
    return 0;
  std::size_t total = 0;
  for (const auto& slot : impl_->storage->slots)
    if (slot.host)
      total += slot.host->capacity_bytes();
  return total;
}
}  // namespace mmltk::backend::ml::cuda
