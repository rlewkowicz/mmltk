#pragma once
#include <cuda.h>
#include <exception>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace mmltk::frameworks::gpu {
/// Driver callbacks for saving and restoring the exact current CUDA context.
struct CudaContextApi final {
  /// Borrowed callback state, unused by the default driver functions.
  void* context = nullptr;
  /// Read the calling thread's current context, including a null binding.
  CUresult (*get)(void*, CUcontext*) noexcept = [](void*, CUcontext* current) noexcept {
    return cuCtxGetCurrent(current);
  };
  /// Install the supplied driver context on the calling thread.
  CUresult (*set)(void*, CUcontext) noexcept = [](void*, CUcontext current) noexcept {
    return cuCtxSetCurrent(current);
  };
};

/// Report a context failure together with whether safe recovery remains possible.
class CudaContextFailure final : public std::exception {
public:
  /// Preserve whether the caller must retain potentially affected resources.
  explicit CudaContextFailure(bool terminal) noexcept : terminal_(terminal) {}

  /// Return a fixed diagnostic without allocating during error handling.
  [[nodiscard]] const char* what() const noexcept override {
    return "CUDA caller context restoration failed";
  }

  /// Indicate that restoration cannot be trusted and resources must remain retained.
  [[nodiscard]] bool terminal() const noexcept { return terminal_; }

private:
  /// Remember whether context loss or repeated restoration failure ended recovery.
  bool terminal_;
};

/// Identify the resource owner to notify when context custody becomes uncertain.
struct CudaContextOwner final {
  /// Borrowed owner state kept alive until the scope is settled.
  void* state;
  /// Nonthrowing callback that keeps resources alive after abandonment.
  void (*retain)(void*) noexcept;
};

// Captures exact driver identity, including null and same-device isolated contexts.
// Owners reserve physical custody before construction. Run is the explicit
// operation/Finalize boundary; the destructor never performs CUDA or callbacks.
/// Reserve physical custody before creating this scope. Restore the exact caller context explicitly
/// or abandon it before destruction.
class CudaContextScope final {
public:
  /// Capture the caller's context immediately, abandoning on missing callbacks or query failure.
  explicit CudaContextScope(CudaContextOwner owner, CudaContextApi api = {}) noexcept
      : owner_(owner), api_(api) {
    status_ = api_.get && api_.set ? api_.get(api_.context, &previous_) : CUDA_ERROR_INVALID_VALUE;
    if (status_ == CUDA_SUCCESS)
      active_ = true;
    else
      Abandon();
  }

  /// Terminate if restoration remains outstanding at scope exit.
  ~CudaContextScope() {
    if (active_)
      std::terminate();
  }

  /// Keep context restoration the responsibility of a single scope.
  CudaContextScope(const CudaContextScope&) = delete;
  /// Prevent overwriting an unresolved context change.
  CudaContextScope& operator=(const CudaContextScope&) = delete;

  /// Report whether context operations remain available.
  [[nodiscard]] explicit operator bool() const noexcept { return active_; }

  /// Return the latest selection or query result. Finalization records the first restore result
  /// only if the prior status was success.
  [[nodiscard]] CUresult status() const noexcept { return status_; }

  /// Test whether abandonment has made this scope unusable.
  [[nodiscard]] bool terminal() const noexcept { return terminal_; }

  /// Query the live context, abandoning and throwing on query failure.
  [[nodiscard]] CUcontext Current() {
    CUcontext current{};
    if (!active_)
      throw CudaContextFailure(true);
    status_ = api_.get(api_.context, &current);
    if (status_ != CUDA_SUCCESS) {
      Abandon();
      throw CudaContextFailure(true);
    }
    return current;
  }

  /// Switch contexts, abandoning on driver shutdown or destroyed context and throwing on any failed
  /// switch.
  void Select(CUcontext context) {
    if (!active_)
      throw CudaContextFailure(true);
    status_ = api_.set(api_.context, context);
    if (Lost(status_)) {
      Abandon();
      throw CudaContextFailure(true);
    }
    if (status_ != CUDA_SUCCESS)
      throw std::runtime_error("CUDA owner context selection failed");
  }

  /// Stop restoration attempts and notify the resource owner at most once.
  void Abandon() noexcept {
    active_ = false;
    if (std::exchange(terminal_, true))
      return;
    if (owner_.retain)
      owner_.retain(owner_.state);
  }

  /// Restore the saved context, retrying an ordinary failure once and retaining the first error.
  [[nodiscard]] CUresult Finalize() noexcept {
    if (!active_)
      return status_;
    active_ = false;
    const auto first = api_.set(api_.context, previous_);
    if (Lost(first))
      Abandon();
    else if (first != CUDA_SUCCESS && api_.set(api_.context, previous_) != CUDA_SUCCESS)
      Abandon();
    if (status_ == CUDA_SUCCESS)
      status_ = first;
    return status_;
  }

  /// Invoke the operation and settle restoration before returning its result or propagating
  /// failure.
  template <class Operation>
  decltype(auto) Run(Operation&& operation) {
    /// Preserve the callable's return type across explicit restoration.
    using Result = std::invoke_result_t<Operation>;
    try {
      if (!active_)
        throw CudaContextFailure(true);
      if constexpr (std::is_void_v<Result>) {
        std::forward<Operation>(operation)();
        Finish();
      } else {
        Result result = std::forward<Operation>(operation)();
        Finish();
        return result;
      }
    } catch (const CudaContextFailure& error) {
      if (error.terminal())
        Abandon();
      Finish();
      throw;
    } catch (...) {
      if (active_) {
        static_cast<void>(Finalize());
        if (terminal_)
          throw CudaContextFailure(true);
      }
      throw;
    }
  }

private:
  /// Recognize driver shutdown and destroyed contexts as irreversible losses.
  [[nodiscard]] static bool Lost(CUresult status) noexcept {
    return status == CUDA_ERROR_DEINITIALIZED || status == CUDA_ERROR_CONTEXT_IS_DESTROYED;
  }

  /// Translate failed finalization into a context exception carrying terminal state.
  void Finish() {
    if (active_ && Finalize() != CUDA_SUCCESS)
      throw CudaContextFailure(terminal_);
  }

  /// Recipient of the retention notification when recovery becomes impossible.
  CudaContextOwner owner_;
  /// Callbacks used consistently for capture, selection and restoration.
  CudaContextApi api_;
  /// Original driver identity, including an intentionally absent context.
  CUcontext previous_ = nullptr;
  /// Stored operation status retained through finalization.
  CUresult status_ = CUDA_SUCCESS;
  /// Mark a captured context still requiring explicit settlement.
  bool active_ = false;
  /// Latch abandonment so the owner receives only one retention notification.
  bool terminal_ = false;
};
}  // namespace mmltk::frameworks::gpu
