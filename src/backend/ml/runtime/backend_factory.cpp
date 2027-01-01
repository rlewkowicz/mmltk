#include "backend_factory.h"
#include <cuda_runtime_api.h>
#include <cstdint>
#include <exception>
#include <memory>
#include <span>
#include <stdexcept>
#include <chrono>
#include <string>
#include <string_view>
#include <utility>
#include "analysis_provider.h"
#include "tensorrt_runtime.h"
#include "frameworks/gpu/cuda/cuda_context_scope.h"
#include "frameworks/gpu/cuda/cuda_error.h"
#include "frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include "frameworks/gpu/image/image_failure.h"

namespace mmltk::backend::ml::runtime {
void DetectorExecution::Stamp(std::uintptr_t stream, std::uint64_t& destination) noexcept {
  destination = 0;
  static_cast<void>(cudaLaunchHostFunc(
      reinterpret_cast<cudaStream_t>(stream),
      [](void* storage) {
        *static_cast<std::uint64_t*>(storage) =
            static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                           std::chrono::steady_clock::now().time_since_epoch())
                                           .count());
      },
      &destination));
}

void CudaOperationError::Check(const RuntimeStatus status, const char* operation) {
  if (status != kRuntimeSuccess)
    throw CudaOperationError{status, operation};
}

CudaOperationError::CudaOperationError(const RuntimeStatus status, const std::string_view operation)
    : std::runtime_error(std::string(operation) + ": " +
                         cudaGetErrorString(static_cast<cudaError_t>(status))),
      status_(status) {
}

RuntimeStatus runtime_physical_failure(const RuntimeStatus status) noexcept {
  return status == cudaErrorMemoryAllocation ? kRuntimeSuccess : status;
}

RuntimeStatus runtime_physical_failure(const std::exception_ptr& failure) noexcept {
  if (!failure)
    return kRuntimeSuccess;
  RuntimeStatus status = kRuntimeSuccess;
  try {
    std::rethrow_exception(failure);
  } catch (const CudaOperationError& error) {
    status = error.status();
  } catch (const frameworks::gpu::CudaError& error) {
    status = error.status();
  } catch (const frameworks::gpu::CudaContextFailure&) {
    status = cudaErrorUnknown;
  } catch (const frameworks::gpu::ImageFailure& error) {
    status = runtime_physical_failure(error.primary());
    if (status == kRuntimeSuccess)
      status = runtime_physical_failure(error.secondary());
    if (status == kRuntimeSuccess && frameworks::gpu::is_image_execution_failure(failure))
      status = cudaErrorUnknown;
  } catch (...) {
  }
  return runtime_physical_failure(status);
}

void finish_capture(std::exception_ptr issue, std::exception_ptr cleanup,
                    RuntimeFailureClassifier& classify) {
  if (cleanup && !(classify(issue) == cudaErrorStreamCaptureUnsupported &&
                   classify(cleanup) == cudaErrorStreamCaptureInvalidated))
    throw frameworks::gpu::ImageStreamExecutionFailure(std::move(issue), std::move(cleanup));
  if (issue)
    std::rethrow_exception(issue);
}

/// Keeps an unsuccessfully closed backend and its retirement reservation alive together.
struct RuntimeBackend::TerminalCustody final {
  /// Reserves terminal storage for a backend whose physical settlement cannot be proved.
  frameworks::gpu::ReservedCudaRetirement retirement;
  /// Takes ownership of the backend if the final shared release cannot close it safely.
  std::unique_ptr<RuntimeBackend> native;
};

RuntimeBackend::RuntimeBackend(const std::int32_t device,
                               const BorrowedCommandStream command_stream)
    : terminal_(std::make_shared<TerminalCustody>()), lane_(device, command_stream) {
}

std::shared_ptr<RuntimeBackend> RuntimeBackend::Own(std::unique_ptr<RuntimeBackend> native) {
  auto* lane = native.get();
  return {lane, [owner = std::move(native)](RuntimeBackend*) mutable noexcept {
            // Weak observers can keep a shared_ptr deleter around after its last strong reference.
            auto resource = std::move(owner);
            const auto status = resource->Close();
            if (status != kRuntimeSuccess) {
              auto terminal = std::move(resource->terminal_);
              terminal->native = std::move(resource);
              auto& lease = terminal->retirement.lease;
              std::move(lease).Install(
                  frameworks::gpu::TerminalCudaCustody::Share(std::move(terminal)),
                  static_cast<cudaError_t>(status));
            }
          }};
}

std::int32_t RuntimeBackend::device() const noexcept {
  return lane_.device();
}

BorrowedCommandStream RuntimeBackend::command_stream() const noexcept {
  return lane_.command_stream();
}

RuntimeBackend::~RuntimeBackend() = default;

/// Waits for competing operations while allowing a reentrant owner callback to observe a busy lane
/// without blocking. The lock is released before invoking user code.
class RuntimeBackend::LaneAccess final {
public:
  /// Claim the lane's thread slot or decline immediate reentry by the owning thread.
  explicit LaneAccess(RuntimeBackend& lane) noexcept : thread_(lane.operation_thread_) {
    const auto self = std::this_thread::get_id();
    std::thread::id previous{};
    while (!thread_.compare_exchange_strong(previous, self, std::memory_order_acquire,
                                            std::memory_order_relaxed)) {
      if (previous == self)
        return;
      thread_.wait(previous, std::memory_order_relaxed);
      previous = {};
    }
    acquired_ = true;
  }

  /// Release an acquired thread slot and wake one competing operation.
  ~LaneAccess() {
    if (acquired_) {
      thread_.store({}, std::memory_order_release);
      thread_.notify_one();
    }
  }

  /// Check whether this scope obtained exclusive lane access.
  explicit operator bool() const noexcept { return acquired_; }

  /// Prevent a copied guard from releasing the same lane twice.
  LaneAccess(const LaneAccess&) = delete;
  /// Disallow replacement of an active lane claim.
  LaneAccess& operator=(const LaneAccess&) = delete;

private:
  /// Borrows the backend's atomic thread identity for serialized operations.
  std::atomic<std::thread::id>& thread_;
  /// Marks the guard that must clear the thread identity on destruction.
  bool acquired_ = false;
};

RuntimeSubmission RuntimeBackend::Run(const RuntimeTensorBuffer& input,
                                      std::span<RuntimeTensorBuffer> outputs,
                                      const RuntimeOutputBinding output_binding,
                                      const RuntimeContinuation continuation,
                                      std::shared_ptr<void> retained_storage,
                                      RuntimeFailureClassifier& classify_failure,
                                      RuntimeExecutionPurpose purpose) {
  auto owner = weak_from_this().lock();
  if (!owner)
    throw std::logic_error("runtime lane must have shared lifetime ownership");
  std::shared_ptr<void> released;
  LaneAccess access(*this);
  if (!access)
    throw std::logic_error("runtime lane is not available for submission");
  const std::uint64_t generation = ClaimIssuing();
  bool may_have_work = output_binding.bind.has_value();
  try {
    if (output_binding.bind)
      (*output_binding.bind)(device(), command_stream().native_handle, outputs);
    ValidateRuntimeTensorSet(model_info(), input, outputs);
    may_have_work = true;
    const RawSubmission submitted = Submit(input, outputs, continuation, purpose);
    active_submission_.emplace(
        ActiveSubmission{.receipt = submitted, .retained_storage = std::move(retained_storage)});
    state_ = LaneState::Active;
    if (submitted.device != device() || submitted.output_count != outputs.size() ||
        !submitted.stream || submitted.stream != command_stream() ||
        submitted.completion_event == 0U) {
      const auto retired = SettleActive(false, LaneState::Idle, released);
      if (retired != kRuntimeSuccess)
        throw CudaOperationError{retired, "invalid runtime submission retirement"};
      throw std::runtime_error("runtime backend returned an invalid submission receipt");
    }
    return RuntimeSubmission{std::move(owner),           generation,
                             submitted.device,           submitted.stream,
                             submitted.completion_event, submitted.output_count};
  } catch (...) {
    RuntimeStatus retirement_failure = kRuntimeSuccess;
    if (state_ == LaneState::Issuing) {
      const RawSubmission issued{.device = device(), .stream = command_stream()};
      const auto settled = may_have_work ? lane_.Retire(issued) : kRuntimeSuccess;
      if (settled != kRuntimeSuccess) {
        const auto primary = classify_failure(std::current_exception());
        active_submission_.emplace(
            ActiveSubmission{.receipt = issued, .retained_storage = std::move(retained_storage)});
        state_ = LaneState::Terminal;
        first_failure_ = primary != kRuntimeSuccess ? primary : settled;
        if (primary == kRuntimeSuccess)
          retirement_failure = settled;
      } else
        state_ = LaneState::Idle;
    }
    if (output_binding.discard)
      (*output_binding.discard)();
    if (retirement_failure != kRuntimeSuccess)
      throw CudaOperationError{retirement_failure, "unsettled runtime submission"};
    throw;
  }
}

void RuntimeBackend::ReleaseAfterCompletion(RuntimeSubmission&& submission) {
  if (submission.owner_.get() != this)
    throw std::invalid_argument("runtime submission does not belong to this active lane");
  auto keep_alive = submission.owner_;
  std::shared_ptr<void> released;
  RuntimeStatus completed{};
  {
    LaneAccess access(*this);
    if (!access || state_ != LaneState::Active || !active_submission_ ||
        submission.generation_ != generation_)
      throw std::invalid_argument("runtime submission is not the active lane receipt");
    completed = SettleActive(true, LaneState::Idle, released);
  }
  submission.Disarm();
  if (completed != kRuntimeSuccess)
    throw CudaOperationError{completed, "runtime submission completion observation failed"};
}

void RuntimeBackend::AbandonSubmission(const std::uint64_t generation) noexcept {
  std::shared_ptr<void> released;
  LaneAccess access(*this);
  if (access && state_ == LaneState::Active && generation == generation_ && active_submission_)
    static_cast<void>(SettleActive(false, LaneState::Idle, released));
}

RuntimeStatus RuntimeBackend::Close() noexcept {
  std::shared_ptr<void> released;
  LaneAccess access(*this);
  if (!access)
    return cudaErrorNotReady;
  if (state_ == LaneState::Closed)
    return kRuntimeSuccess;
  if (state_ == LaneState::Terminal)
    return first_failure_;
  state_ = LaneState::Closing;
  if (active_submission_) {
    const auto settled = SettleActive(false, LaneState::Closing, released);
    if (settled != kRuntimeSuccess)
      return settled;
  }
  const auto status = CloseResources();
  if (status != kRuntimeSuccess)
    return RememberFailure(status);
  state_ = LaneState::Closed;
  first_failure_ = kRuntimeSuccess;
  return kRuntimeSuccess;
}

RuntimeStatus RuntimeBackend::CloseResources() noexcept {
  const RuntimeStatus selected = lane_.Select();
  if (selected != kRuntimeSuccess)
    return selected;
  const RuntimeStatus released = ReleaseBackendResources();
  if (released != kRuntimeSuccess)
    return released;
  return lane_.Close();
}

std::uint64_t RuntimeBackend::ClaimIssuing() {
  if (first_failure_ != kRuntimeSuccess)
    throw CudaOperationError{first_failure_, "unsettled runtime submission"};
  if (state_ != LaneState::Idle)
    throw std::logic_error("runtime lane is not available for submission");
  state_ = LaneState::Issuing;
  if (++generation_ == 0U)
    ++generation_;
  return generation_;
}

RuntimeStatus RuntimeBackend::RememberFailure(const RuntimeStatus status) noexcept {
  if (first_failure_ == kRuntimeSuccess)
    first_failure_ = status;
  return first_failure_;
}

RuntimeStatus RuntimeBackend::SettleActive(const bool observe, const LaneState succeeded,
                                           std::shared_ptr<void>& released) noexcept {
  state_ = LaneState::Settling;
  const auto status = observe ? lane_.Observe() : lane_.Retire(active_submission_->receipt);
  if (status != kRuntimeSuccess) {
    state_ = LaneState::Closing;
    return RememberFailure(status);
  }
  released = std::move(active_submission_->retained_storage);
  active_submission_.reset();
  state_ = succeeded;
  return kRuntimeSuccess;
}

RuntimeBackend::CudaLane::CudaLane(const std::int32_t device,
                                   const BorrowedCommandStream command_stream)
    : device_(device), stream_(command_stream.native_handle), owns_stream_(!command_stream) {
  if (device_ < 0)
    throw std::invalid_argument("runtime CUDA lane device is invalid");
  Activate();
  if (owns_stream_) {
    cudaStream_t stream = nullptr;
    CudaOperationError::Check(cudaStreamCreateWithFlags(&stream, cudaStreamNonBlocking),
                              "cudaStreamCreateWithFlags");
    stream_ = reinterpret_cast<std::uintptr_t>(stream);
  }
  cudaEvent_t completion = nullptr;
  const cudaError_t event_status = cudaEventCreateWithFlags(&completion, cudaEventDisableTiming);
  if (event_status != cudaSuccess) {
    if (owns_stream_ && stream_ != 0U)
      static_cast<void>(cudaStreamDestroy(reinterpret_cast<cudaStream_t>(stream_)));
    stream_ = 0U;
    throw CudaOperationError{static_cast<RuntimeStatus>(event_status), "cudaEventCreateWithFlags"};
  }
  completion_ = reinterpret_cast<std::uintptr_t>(completion);
  open_ = true;
}

RuntimeBackend::CudaLane::~CudaLane() noexcept {
  static_cast<void>(Close());
}

void RuntimeBackend::CudaLane::Activate() const {
  CudaOperationError::Check(Select(), "cudaSetDevice");
}

void RuntimeBackend::CudaLane::Synchronize() const {
  Activate();
  CudaOperationError::Check(cudaStreamSynchronize(reinterpret_cast<cudaStream_t>(stream_)),
                            "cudaStreamSynchronize");
}

void RuntimeBackend::CudaLane::Record(const RuntimeContinuation continuation) const {
  Activate();
  if (continuation.timing)
    DetectorExecution::Stamp(stream_, continuation.timing->end_ns);
  if (continuation.enqueue)
    (*continuation.enqueue)(device_, stream_);
  CudaOperationError::Check(cudaEventRecord(reinterpret_cast<cudaEvent_t>(completion_),
                                            reinterpret_cast<cudaStream_t>(stream_)),
                            "cudaEventRecord");
}

RuntimeStatus RuntimeBackend::CudaLane::Select() const noexcept {
  return static_cast<RuntimeStatus>(cudaSetDevice(device_));
}

RuntimeStatus RuntimeBackend::CudaLane::Observe() const noexcept {
  const auto selected = Select();
  return selected == kRuntimeSuccess ? static_cast<RuntimeStatus>(cudaEventSynchronize(
                                           reinterpret_cast<cudaEvent_t>(completion_)))
                                     : selected;
}

RuntimeStatus RuntimeBackend::CudaLane::Retire(const RawSubmission& submission) const noexcept {
  const auto selected = Select();
  if (selected != kRuntimeSuccess)
    return selected;
  const auto event = reinterpret_cast<cudaEvent_t>(submission.completion_event);
  if (event != nullptr)
    return static_cast<RuntimeStatus>(cudaEventSynchronize(event));
  if (!submission.stream)
    return static_cast<RuntimeStatus>(cudaErrorInvalidResourceHandle);
  return static_cast<RuntimeStatus>(
      cudaStreamSynchronize(reinterpret_cast<cudaStream_t>(submission.stream.native_handle)));
}

RuntimeStatus RuntimeBackend::CudaLane::Close() noexcept {
  const auto selected = Select();
  if (selected != kRuntimeSuccess)
    return selected;
  if (completion_ != 0U) {
    const auto status = cudaEventDestroy(reinterpret_cast<cudaEvent_t>(completion_));
    if (status != cudaSuccess)
      return static_cast<RuntimeStatus>(status);
    completion_ = 0U;
  }
  if (owns_stream_ && stream_ != 0U) {
    const auto status = cudaStreamDestroy(reinterpret_cast<cudaStream_t>(stream_));
    if (status != cudaSuccess)
      return static_cast<RuntimeStatus>(status);
  }
  stream_ = 0U;
  open_ = false;
  return kRuntimeSuccess;
}

std::int32_t RuntimeBackend::CudaLane::device() const noexcept {
  return device_;
}

BorrowedCommandStream RuntimeBackend::CudaLane::command_stream() const noexcept {
  return {.native_handle = stream_, .valid = open_};
}

std::uintptr_t RuntimeBackend::CudaLane::native_stream() const noexcept {
  return stream_;
}

RuntimeBackend::RawSubmission RuntimeBackend::CudaLane::Receipt(
    const std::size_t output_count) const noexcept {
  return {.device = device_,
          .stream = command_stream(),
          .completion_event = completion_,
          .output_count = output_count};
}
}  // namespace mmltk::backend::ml::runtime
