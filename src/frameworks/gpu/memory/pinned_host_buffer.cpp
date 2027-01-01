#include "pinned_host_buffer.h"
#include "pch_std.h"
#include "pch_linux.h"
#include "common/io/scoped_fd.h"
#include "common/system/numa_memory.h"
#include "frameworks/gpu/cuda/device_execution.h"
#include "frameworks/gpu/cuda/cuda_error.h"
#include "frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"

namespace mmltk::frameworks::gpu {
namespace {
/// Raises a diagnostic with the operation and numeric CUDA status on failure.
void check(CUresult error, const char* operation) {
  if (error != CUDA_SUCCESS)
    throw std::runtime_error(std::string(operation) + ": CUDA status " + std::to_string(error));
}
}  // namespace

/// Keeps local pages and their driver registration together through normal or terminal release.
struct PinnedHostBuffer::State {
  /// Selects the owner context, NUMA node and cross-context registration policy.
  State(CUcontext owner, int node, bool shared) : context(owner), memory(node), portable(shared) {}

  /// CUDA context used for registration and synchronization before retirement.
  CUcontext context;
  /// Owns the verified local pages underlying the host pointer.
  mmltk::common::system::NumaMemory memory;
  /// Requests registration visible across CUDA contexts.
  bool portable;
  /// Tracks whether driver unregistration is still owed.
  bool registered = false;
  /// Prevents reuse when completion or page custody could not be established.
  bool unsafe = false;
};

/// Reserves failure retention independently of page allocation and optional diagnostics.
struct PinnedHostBuffer::Retention {
  /// Shares retirement admission across replacement and original host storage.
  std::shared_ptr<TerminalCudaRetirementOwner> terminal;
  /// Preallocated custody slot for pages that cannot be safely unregistered.
  TerminalCudaRetirementLease lease;
  /// Optional append-only destination for NUMA transfer records.
  mmltk::common::io::ScopedFd trace;

  /// Reserves a terminal slot and opens the configured transfer trace when requested.
  Retention(std::shared_ptr<TerminalCudaRetirementOwner> owner)
      : terminal(owner ? std::move(owner) : std::make_shared<TerminalCudaRetirementOwner>(2U)),
        lease(ReserveTerminalCudaLease(*terminal)) {
    if (const auto* path = std::getenv("MMLTK_NUMA_TRANSFER_TRACE_FILE"); path && *path)
      trace.reset(::open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600));
  }
};

PinnedHostBuffer::PinnedHostBuffer(CUcontext context,
                                   const mmltk::common::system::ExecutionPlacement& placement,
                                   bool portable, Register registration,
                                   std::shared_ptr<TerminalCudaRetirementOwner> retirement,
                                   Operations operations)
    : operations_(operations),
      registration_(registration),
      placement_(placement),
      retention_(std::make_unique<Retention>(std::move(retirement))),
      state_(std::make_shared<State>(context, placement.numa_node, portable)) {
  if (!context || !registration || !operations.synchronize || !operations.unregister ||
      placement.cpus.empty())
    throw std::invalid_argument("pinned host buffer requires an owning context and placement");
}

PinnedHostBuffer::~PinnedHostBuffer() noexcept {
  if (!state_->registered || state_->unsafe)
    return;
  static_cast<void>(Release(true));
}

void PinnedHostBuffer::Quarantine(cudaError_t failure) noexcept {
  state_->unsafe = true;
  if (retention_->lease)
    std::move(retention_->lease)
        .Install(TerminalCudaCustody::Share(std::shared_ptr<State>{state_}), failure);
}

std::unique_ptr<PinnedHostBuffer> PinnedHostBuffer::ForCurrentDevice(
    bool portable, std::shared_ptr<TerminalCudaRetirementOwner> retirement, Operations operations,
    Register registration) {
  CUcontext context{};
  CUdevice device{};
  check(cuCtxGetCurrent(&context), "resolve local host allocation context");
  if (!context) {
    // A fresh runtime thread can select its default device without activating
    // its primary context. Preserve an existing driver context; otherwise bind
    // the already selected runtime device before using driver allocation APIs.
    int selected{};
    ensure_cuda_ok(cudaGetDevice(&selected), "resolve pinned host runtime device");
    ensure_cuda_ok(cudaSetDevice(selected), "activate pinned host runtime device");
    check(cuCtxGetCurrent(&context), "resolve activated host allocation context");
  }
  check(cuCtxGetDevice(&device), "resolve local host allocation device");
  const int node =
      mmltk::common::system::bound_memory_node(mmltk::common::system::capture_memory_policy());
  const auto execution =
      resolve_device_execution(device, mmltk::common::system::NumaTopology::Capture(), node);
  return std::make_unique<PinnedHostBuffer>(context, execution.placement, portable, registration,
                                            std::move(retirement), operations);
}

std::unique_ptr<PinnedHostBuffer> PinnedHostBuffer::ForExecution(const DeviceExecution* execution,
                                                                 bool portable,
                                                                 const char* operation) {
  if (!execution)
    return ForCurrentDevice();
  CUcontext current{};
  ensure_cuda_driver_ok(cuCtxGetCurrent(&current), operation);
  return std::make_unique<PinnedHostBuffer>(current, execution->placement, portable);
}

void PinnedHostBuffer::lock_resident_pages() {
  if (!state_ || !state_->registered)
    throw std::logic_error("cannot admit unregistered capture pages");
  state_->memory.lock_pages();
}

void PinnedHostBuffer::ensure_bytes(std::size_t bytes) {
  static_cast<void>(Grow(bytes, false));
}

bool PinnedHostBuffer::try_ensure_bytes(std::size_t bytes) {
  return Grow(bytes, true);
}

bool PinnedHostBuffer::try_ensure_settled_bytes(std::size_t bytes) {
  if (bytes > capacity_bytes())
    ensure_cuda_ok(static_cast<cudaError_t>(ReleaseSettled()),
                   "release settled pinned host pages for growth");
  try {
    return try_ensure_bytes(bytes);
  } catch (const std::bad_alloc&) {
    return false;
  }
}

bool PinnedHostBuffer::Grow(std::size_t bytes, bool permit_refusal) {
  if (state_->unsafe || !retention_->terminal->admission_open())
    throw std::runtime_error("pinned host custody is unproved");
  if (bytes <= capacity_bytes())
    return true;
  // The candidate owns its own physical retirement lease before registration.
  // Failure at any subsequent boundary leaves both allocations under RAII custody.
  PinnedHostBuffer replacement(state_->context, placement_, state_->portable, registration_,
                               retention_->terminal, operations_);
  try {
    replacement.state_->memory.ensure_bytes(bytes);
  } catch (const std::system_error& error) {
    if (permit_refusal && error.code() == std::errc::not_enough_memory)
      return false;
    throw;
  }
  CUresult registered = CUDA_SUCCESS;
  CudaContextScope scope({&replacement,
                          [](void* owner) noexcept {
                            static_cast<PinnedHostBuffer*>(owner)->Quarantine(cudaErrorUnknown);
                          }},
                         operations_.context);
  scope.Run([&] {
    scope.Select(state_->context);
    registered = registration_(replacement.data(), replacement.capacity_bytes(),
                               state_->portable ? CU_MEMHOSTREGISTER_PORTABLE : 0);
    if (permit_refusal && registered == CUDA_ERROR_OUT_OF_MEMORY)
      return;
    check(registered, "register strictly local host pages");
    replacement.state_->registered = true;
    replacement.log("registered", bytes);
  });
  if (registered == CUDA_ERROR_OUT_OF_MEMORY)
    return false;
  check(Release(true), "release pinned host growth");
  state_.swap(replacement.state_);
  return true;
}

void PinnedHostBuffer::log(const char* event, std::size_t active_bytes) const noexcept {
  if (retention_->trace.get() < 0)
    return;
  char record[384];
  const int size = std::snprintf(
      record, sizeof(record),
      "{\"event\":\"%s\",\"owner_context\":%llu,\"node\":%d,\"allocation\":%llu,\"capacity_bytes\":"
      "%zu,"
      "\"active_bytes\":%zu,\"portable\":%s,\"pages\":\"owned-local-verified\"}\n",
      event, static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(state_->context)),
      node(), static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(data())),
      capacity_bytes(), active_bytes, state_->portable ? "true" : "false");
  if (size > 0 && static_cast<std::size_t>(size) < sizeof(record)) {
    const auto written = ::write(retention_->trace.get(), record, static_cast<std::size_t>(size));
    (void)written;
  }
}

CUresult PinnedHostBuffer::Release() noexcept {
  const auto released = Release(true);
  return released == CUDA_SUCCESS && !retention_->terminal->admission_open() ? CUDA_ERROR_UNKNOWN
                                                                             : released;
}

CUresult PinnedHostBuffer::ReleaseSettled() noexcept {
  return Release(false);
}

CUresult PinnedHostBuffer::Release(bool synchronize) noexcept {
  if (state_->unsafe)
    return CUDA_ERROR_UNKNOWN;
  if (!state_->registered) {
    state_->memory.reset();
    return CUDA_SUCCESS;
  }
  if (!retention_->terminal->admission_open()) {
    Quarantine(cudaErrorUnknown);
    return CUDA_ERROR_UNKNOWN;
  }
  CUresult result = CUDA_SUCCESS;
  // Retire after the context scope finishes so a second failure restoring the
  // caller cannot replace the original synchronization or unregister result.
  CudaContextScope scope({}, operations_.context);
  try {
    scope.Run([&] {
      scope.Select(state_->context);
      if (synchronize)
        result = operations_.synchronize(operations_.context.context);
      if (result != CUDA_SUCCESS)
        return;
      result = operations_.unregister(operations_.context.context, state_->memory.data());
      if (result != CUDA_SUCCESS)
        return;
      state_->registered = false;
      log("unregistered");
    });
  } catch (...) {
    if (result == CUDA_SUCCESS)
      result = scope.status() == CUDA_SUCCESS ? CUDA_ERROR_UNKNOWN : scope.status();
  }
  if (result != CUDA_SUCCESS) {
    Quarantine(static_cast<cudaError_t>(result));
    return result;
  }
  state_->memory.reset();
  return CUDA_SUCCESS;
}

void* PinnedHostBuffer::data() const noexcept {
  return state_->memory.data();
}

std::size_t PinnedHostBuffer::capacity_bytes() const noexcept {
  return state_->memory.capacity_bytes();
}

int PinnedHostBuffer::node() const noexcept {
  return state_->memory.node();
}
}  // namespace mmltk::frameworks::gpu
