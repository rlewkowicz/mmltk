#pragma once
#include <cuda_runtime_api.h>
#include <atomic>
#include <exception>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <string_view>
#include <stdexcept>
#include <utility>
#include "backend/ml/runtime/backend_factory.h"
#include "controller/contracts/application_boundary.h"
#include "controller/contracts/compute.h"
#include "controller/subsystems/system/compute_runtime.h"
#include "controller/runtime/local_run.h"
#include <mutex>
#include "frameworks/gpu/cuda/device_execution.h"
#include "frameworks/gpu/cuda/cuda_device_scope.h"
#include "frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include "frameworks/gpu/image/image_failure.h"

namespace mmltk::frameworks::gpu {
class TerminalCudaRetirementAuthority;
}

namespace mmltk::controller::detail {
/// Creates a missing runtime and records unsafe construction failures before propagating them.
template <class Runtime, class Owner>
bool construct_compute_runtime(
    Owner& runtime, std::optional<DirectComputeConfiguration>& recorded,
    const std::function<std::unique_ptr<Runtime>(DirectComputeConfiguration)>& factory,
    const DirectComputeConfiguration& configuration, std::atomic_bool& unsafe,
    const char* unavailable = "compute runtime is unavailable") {
  if (runtime)
    return false;
  std::unique_ptr<Runtime> created;
  try {
    created = factory(configuration);
  } catch (...) {
    if (mmltk::frameworks::gpu::is_image_execution_failure(std::current_exception()))
      unsafe = true;
    throw;
  }
  runtime = std::move(created);
  recorded = configuration;
  if (!runtime)
    throw std::runtime_error(unavailable);
  return true;
}

/// Emits only accepted progress snapshots outside the state lock.
template <class Progress, class Event>
void publish_compute_progress(std::mutex& mutex, contracts::ComputeUiState& state,
                              const contracts::ComputeProgress& progress,
                              const SystemEventSink<Event>& events) noexcept {
  auto snapshot = observe_compute_progress(mutex, state, progress);
  if (snapshot)
    direct::PublishLazyNoexcept(events, [&] { return Event{Progress{std::move(*snapshot)}}; });
}

/// Requires serialized use and a joined worker before retirement. Reuses matching runtimes and
/// permanently blocks admission after uncertain retirement.
template <class Runtime>
class UniqueComputeRuntime final {
  /// Constructs the runtime for a selected compute placement.
  using Factory = std::function<std::unique_ptr<Runtime>(DirectComputeConfiguration)>;
  /// Checks additional output custody without throwing during teardown.
  using Unsafe = std::move_only_function<bool() const noexcept>;

public:
  /// Requires a factory and resolver and accepts an optional output safety check.
  UniqueComputeRuntime(Factory factory, const DirectComputeResolver& resolver,
                       Unsafe additional = {})
      : factory_(std::move(factory)), additional_(std::move(additional)) {
    if (!factory_ || !resolver)
      throw contracts::UnavailableError(
          "compute runtime factory or placement resolver is unavailable");
  }

  /// Reports a latched runtime failure or an unsafe dependent output.
  [[nodiscard]] bool unavailable() const noexcept { return failed_ || unsafe_output(); }

  /// Reuses matching configuration or retires it before constructing a replacement, rejecting
  /// unsafe custody.
  Runtime& Acquire(const DirectComputeConfiguration& configuration,
                   const char* output_error = "compute CUDA retirement is unproved") {
    if (runtime_ && configuration_ != configuration) {
      Retire();
      if (unavailable())
        throw contracts::UnavailableError("compute CUDA retirement is unproved");
    }
    if (failed_)
      throw contracts::UnavailableError("compute CUDA retirement is unproved");
    if (unsafe_output())
      throw contracts::UnavailableError(output_error);
    construct_compute_runtime(runtime_, configuration_, factory_, configuration, failed_);
    return *runtime_;
  }

  /// Retires the runtime after operation failure or unsafe physical custody.
  void Settle(const contracts::ComputeTerminal& terminal) noexcept {
    if (terminal.outcome == contracts::ComputeOperationOutcome::Failed ||
        (runtime_ && runtime_->HasUnsafeCustody()))
      Retire();
  }

  /// Cancels and joins the owner's worker before attempting final retirement.
  void Shutdown(direct::LocalRun& run, std::mutex& mutex,
                contracts::ComputeUiState& state) noexcept {
    static_cast<void>(stop_compute(run, mutex, state));
    run.StopAndJoin();
    Retire();
  }

  /// Closes safe resources and retains the runtime on failure or unresolved output custody.
  void Retire() noexcept {
    if (failed_ || !runtime_)
      return;
    if (runtime_->HasUnsafeCustody() || unsafe_output()) {
      failed_ = true;
      return;
    }
    try {
      runtime_->Close();
    } catch (...) {
      failed_ = true;
      return;
    }
    if (runtime_->HasUnsafeCustody() || unsafe_output()) {
      failed_ = true;
      return;
    }
    runtime_.reset();
    configuration_.reset();
  }

private:
  /// Consults the optional dependent output check before release.
  [[nodiscard]] bool unsafe_output() const noexcept { return additional_ && additional_(); }

  /// Supplies a fresh runtime when configuration changes or prior work failed.
  Factory factory_;
  /// Observes unsafe state in resources owned outside this runtime.
  Unsafe additional_;
  /// Records the placement used to create the retained runtime.
  std::optional<DirectComputeConfiguration> configuration_;
  /// Owns the current session through explicit retirement.
  std::unique_ptr<Runtime> runtime_;
  /// Permanently prevents acquisition after uncertain construction or cleanup.
  std::atomic_bool failed_ = false;
};

/// Reserves retention before CUDA work. Retains the complete owner for unsettled execution or
/// restoration and rethrows ordinary failures.
void RunWithRetainedCudaContext(std::shared_ptr<void>,
                                mmltk::frameworks::gpu::TerminalCudaRetirementAuthority&,
                                std::string_view, std::function_ref<void()>);

/// Owns a compute stream and backend retirement callback for one resolved device.
class CudaRuntimeResources final {
public:
  /// Closes the backend session after outstanding stream work settles.
  using Close = std::move_only_function<void()>;
  /// Runs a command with a borrowed stream and returns its compute outcome.
  using Work = std::move_only_function<contracts::ComputeTerminal(
      mmltk::backend::ml::runtime::BorrowedCommandStream)>;

  /// Provides replaceable device and stream operations for resource management.
  struct Operations final {
    /// Selects the owner device and restores the caller's prior selection.
    frameworks::gpu::CudaDeviceApi device = frameworks::gpu::cuda_runtime_device_api();
    /// Borrows callback state that must survive all stream operations.
    void* context = nullptr;
    /// Creates the command stream with requested flags and returns CUDA status.
    cudaError_t (*create)(void*, cudaStream_t*, unsigned) = [](void*, cudaStream_t* stream,
                                                               unsigned flags) {
      return cudaStreamCreateWithFlags(stream, flags);
    };
    /// Waits for submitted commands and reports execution status.
    cudaError_t (*synchronize)(void*, cudaStream_t) = [](void*, cudaStream_t stream) {
      return cudaStreamSynchronize(stream);
    };
    /// Destroys the settled stream and reports cleanup status.
    cudaError_t (*destroy)(void*, cudaStream_t) = [](void*, cudaStream_t stream) {
      return cudaStreamDestroy(stream);
    };
  };

  /// Creates a nonblocking stream using the resolved placement and default CUDA operations.
  CudaRuntimeResources(DirectComputeConfiguration, Close);
  /// Validates placement and injected callbacks before creating the owned stream.
  CudaRuntimeResources(DirectComputeConfiguration, Close, Operations);
  /// Attempts retirement without repeating CUDA operations after unsafe custody.
  ~CudaRuntimeResources() noexcept;
  /// Preserves a single retirement owner for the CUDA stream.
  CudaRuntimeResources(const CudaRuntimeResources&) = delete;
  /// Prevents copying live stream and session cleanup obligations.
  CudaRuntimeResources& operator=(const CudaRuntimeResources&) = delete;
  /// Rejects retired or unsafe resources. Synchronizes successful work by default and preserves the
  /// completed count when cancellation follows work.
  [[nodiscard]] contracts::ComputeTerminal Run(Work, std::stop_token, bool settle = true);
  /// Settles work, closes the session and destroys its stream once, reporting failures.
  void Retire();
  /// Returns the admitted GPU ordinal used by compute commands.
  [[nodiscard]] int device() const noexcept;
  /// Signals that terminal retention has closed further admission.
  [[nodiscard]] bool HasUnsafeCustody() const noexcept;

private:
  struct State;
  /// Encapsulates a single operation executed under device selection.
  using Command = std::move_only_function<void()>;
  /// Applies worker CPU policy before entering the device scope.
  void WithExecution(Command);
  /// Attempts device restoration before propagating errors and retains resources if restoration
  /// fails.
  void WithDevice(Command);
  /// Synchronizes the stream and retains the resource group on failure.
  void Settle();
  /// Attempts safe retirement during unwinding without propagating cleanup errors.
  void Release() noexcept;
  /// Moves an unresolved resource group into preallocated terminal custody once.
  void Retain(cudaError_t) noexcept;
  /// Keeps the session callback and stream alive throughout execution and recovery.
  std::shared_ptr<State> state_;
  /// Reserves emergency storage before any operation can leave resources unsafe.
  frameworks::gpu::ReservedCudaRetirement retirement_;
};

/// Couples a backend session to its CUDA execution and retirement resources. Shared session
/// ownership preserves unsettled resources even if construction unwinds.
template <class Session>
class CudaSessionRuntimeState {
  /// Shares the session with the close callback through constructor unwinding and retirement.
  std::shared_ptr<Session> session_owner_ = std::make_shared<Session>();

public:
  /// Binds the session lifetime to the configured stream and checks backend closure status.
  explicit CudaSessionRuntimeState(const DirectComputeConfiguration config)
      : session(*session_owner_), resources(config, [owner = session_owner_] {
          if (static_cast<int>(owner->Close()) != 0)
            throw std::runtime_error("compute session CUDA retirement failed");
        }) {}

  /// Borrows the backend object retained by this state and its close callback.
  Session& session;
  /// Controls work submission and safe retirement of the associated session.
  CudaRuntimeResources resources;
};
}  // namespace mmltk::controller::detail
