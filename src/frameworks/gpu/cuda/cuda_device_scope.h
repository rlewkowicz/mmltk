#pragma once
#include <cuda_runtime_api.h>
#include <atomic>
#include <exception>
#include <utility>
#include "cuda_custody_status.h"
#include "resource_owner_command_authority.h"

namespace mmltk::frameworks::gpu {
/// Borrowed operations for inspecting and selecting the calling thread's CUDA device.
struct CudaDeviceApi final {
  /// Opaque callback state valid through device restoration.
  void* context = nullptr;
  /// Write the current device ordinal and return the query status.
  cudaError_t (*get)(void*, int*) noexcept = nullptr;
  /// Select a device ordinal and return the runtime status.
  cudaError_t (*set)(void*, int) noexcept = nullptr;
};

/// Atomically retain the first unsuccessful CUDA result, ignoring successes and later failures.
inline void record_first_cuda_failure(std::atomic<cudaError_t>& target,
                                      const cudaError_t failure) noexcept {
  if (failure == cudaSuccess)
    return;
  cudaError_t expected = cudaSuccess;
  static_cast<void>(target.compare_exchange_strong(expected, failure, std::memory_order_acq_rel,
                                                   std::memory_order_acquire));
}

/// Return device selection callbacks backed by the production CUDA runtime.
[[nodiscard]] CudaDeviceApi cuda_runtime_device_api() noexcept;

/// Pair a resource's CUDA ordinal with its optional failure recipient.
struct CudaDeviceOwner final {
  /// Owning device ordinal, negative when unspecified.
  int device = -1;
  /// Borrowed resource owner passed back on failure.
  void* context = nullptr;
  /// Nonthrowing receiver for failures that compromise device or resource recovery.
  void (*record_failure)(void*, cudaError_t) noexcept = nullptr;
};

/// Bind a borrowed owner and its failure method to a device ordinal.
template <class Owner, void (Owner::*RecordFailure)(cudaError_t) noexcept>
[[nodiscard]] CudaDeviceOwner make_cuda_device_owner(Owner* owner, const int device) noexcept {
  return {.device = device,
          .context = owner,
          .record_failure = [](void* context, const cudaError_t failure) noexcept {
            (static_cast<Owner*>(context)->*RecordFailure)(failure);
          }};
}

/// Save the caller's device once across owner switches and require explicit restoration after
/// capture.
class CudaDeviceScope final {
public:
  /// Select the requested ordinal through the runtime without an owner failure callback.
  explicit CudaDeviceScope(const int owner_device) noexcept
      : CudaDeviceScope(CudaDeviceOwner{.device = owner_device}, cuda_runtime_device_api()) {}

  /// Use the runtime to select the supplied owner and route terminal failures.
  explicit CudaDeviceScope(const CudaDeviceOwner owner) noexcept
      : CudaDeviceScope(owner, cuda_runtime_device_api()) {}

  /// Select a device through the supplied callbacks without an owner notification target.
  CudaDeviceScope(const int owner_device, const CudaDeviceApi api) noexcept
      : CudaDeviceScope(CudaDeviceOwner{.device = owner_device}, api) {}

  /// Capture the caller before selection. Check for pending restoration even if selecting the owner
  /// fails.
  CudaDeviceScope(const CudaDeviceOwner owner, const CudaDeviceApi api) noexcept
      : api_(api), active_owner_(owner) {
    if (owner.device < 0 || api_.get == nullptr || api_.set == nullptr)
      return;
    status_ = api_.get(api_.context, &previous_device_);
    if (status_ != cudaSuccess) {
      record_unproved(owner, status_);
      return;
    }
    captured_ = true;
    restoration_required_ = true;
    if (previous_device_ != owner.device) {
      status_ = api_.set(api_.context, owner.device);
      if (status_ != cudaSuccess) {
        record_unproved(owner, status_);
        return;
      }
    }
    status_ = cudaSuccess;
    valid_ = true;
  }

  /// Terminate on an unresolved restoration obligation without a recorded terminal outcome.
  ~CudaDeviceScope() noexcept {
    if (restoration_required_ && !failed_closed_)
      std::terminate();
  }

  /// Keep the saved device and its restoration obligation together.
  CudaDeviceScope(const CudaDeviceScope&) = delete;
  /// Disallow sharing one pending device restoration between scopes.
  CudaDeviceScope& operator=(const CudaDeviceScope&) = delete;

  /// Transfer outstanding restoration and deactivate the source.
  CudaDeviceScope(CudaDeviceScope&& other) noexcept
      : api_(other.api_),
        active_owner_(other.active_owner_),
        previous_device_(other.previous_device_),
        status_(other.status_),
        captured_(std::exchange(other.captured_, false)),
        restoration_required_(std::exchange(other.restoration_required_, false)),
        failed_closed_(std::exchange(other.failed_closed_, false)),
        valid_(std::exchange(other.valid_, false)) {}

  /// Take another scope's state, terminating if the destination still owes restoration.
  CudaDeviceScope& operator=(CudaDeviceScope&& other) noexcept {
    if (this == &other)
      return *this;
    if (restoration_required_ && !failed_closed_)
      std::terminate();
    api_ = other.api_;
    active_owner_ = other.active_owner_;
    previous_device_ = other.previous_device_;
    status_ = other.status_;
    captured_ = std::exchange(other.captured_, false);
    restoration_required_ = std::exchange(other.restoration_required_, false);
    failed_closed_ = std::exchange(other.failed_closed_, false);
    valid_ = std::exchange(other.valid_, false);
    return *this;
  }

  /// Report initial selection success until finalization or transfer. Check subsequent Select
  /// results individually.
  [[nodiscard]] explicit operator bool() const noexcept { return valid_; }

  /// Return the original capture or selection status, initially unknown.
  [[nodiscard]] cudaError_t status() const noexcept { return status_; }

  /// Check whether the caller still owes an explicit restoration attempt.
  [[nodiscard]] bool active() const noexcept { return restoration_required_ && !failed_closed_; }

  /// Confirm that a captured device was restored without closing on terminal failure.
  [[nodiscard]] bool restored() const noexcept {
    return captured_ && !restoration_required_ && !failed_closed_;
  }

  /// Switch the active resource owner without replacing the original caller device.
  [[nodiscard]] cudaError_t Select(const CudaDeviceOwner owner) noexcept {
    if (!captured_ || !restoration_required_ || failed_closed_ || owner.device < 0)
      return cudaErrorInvalidDevice;
    active_owner_ = owner;
    const cudaError_t selected = api_.set(api_.context, owner.device);
    if (selected != cudaSuccess)
      record_unproved(owner, selected);
    return selected;
  }

  /// Route loss of CUDA custody to the currently selected owner.
  void RecordFailure(const cudaError_t status) noexcept {
    if (status != cudaSuccess)
      record_unproved(active_owner_, status);
  }

  /// Restore the caller device, retrying once. A successful retry still reports a failure. If
  /// neither an owner nor a worker accepts repeated ordinary failure, restoration remains
  /// mandatory.
  [[nodiscard]] cudaError_t Finalize() noexcept {
    if (!captured_)
      return status_;
    if (!restoration_required_)
      return status_;
    const cudaError_t first = api_.set(api_.context, previous_device_);
    if (first == cudaSuccess) {
      restoration_required_ = false;
      valid_ = false;
      return status_;
    }
    const bool first_unproved = cuda_custody_unproved(first);
    bool worker_failed = first_unproved && record_terminal(active_owner_, first);
    const cudaError_t retry = api_.set(api_.context, previous_device_);
    if (retry == cudaSuccess) {
      restoration_required_ = false;
      valid_ = false;
      return status_ == cudaSuccess ? first : status_;
    }
    // Preserve the first failed restoration as the resource terminal. A
    // successful retry is an operation failure only; repeated ordinary
    // failure additionally selects the device-neutral worker terminal.
    const bool lost = cuda_custody_unproved(first) || cuda_custody_unproved(retry);
    if (!first_unproved)
      worker_failed = record_terminal(active_owner_, cuda_custody_unproved(retry) ? retry : first);
    if (!worker_failed)
      worker_failed = fail_current_resource_worker();
    // A resource owner callback closes its admission and records the
    // physical terminal even on an owner/shutdown thread where no generic
    // worker failure target is installed.
    failed_closed_ = lost || worker_failed || active_owner_.record_failure != nullptr;
    valid_ = false;
    return status_ == cudaSuccess ? first : status_;
  }

  /// Finalize an active scope and prefer an existing operation failure over a restoration failure.
  [[nodiscard]] cudaError_t FinalizeStatus(const cudaError_t operation_status) noexcept {
    if (!active())
      return operation_status;
    const cudaError_t restoration = Finalize();
    return operation_status == cudaSuccess ? restoration : operation_status;
  }

private:
  /// Notify the owner and report whether a worker accepted a custody failure.
  [[nodiscard]] static bool record_terminal(const CudaDeviceOwner owner,
                                            const cudaError_t status) noexcept {
    if (status == cudaSuccess)
      return false;
    if (owner.record_failure != nullptr)
      owner.record_failure(owner.context, status);
    return cuda_custody_unproved(status) && fail_current_resource_worker();
  }

  /// Escalate only failures that leave resource release unproved.
  static void record_unproved(const CudaDeviceOwner owner, const cudaError_t status) noexcept {
    if (cuda_custody_unproved(status))
      static_cast<void>(record_terminal(owner, status));
  }

  /// Device operations retained for all selection and restoration attempts.
  CudaDeviceApi api_{};
  /// Owner designated by the latest selection attempt, including a failed device switch.
  CudaDeviceOwner active_owner_{};
  /// Device ordinal observed before the first selection.
  int previous_device_ = 0;
  /// Initial capture or selection result retained across subsequent owner switches.
  cudaError_t status_ = cudaErrorUnknown;
  /// Distinguish a saved caller identity from an unsuccessful initial query.
  bool captured_ = false;
  /// Track the obligation created by any successful initial query.
  bool restoration_required_ = false;
  /// Record a terminal outcome that precludes ordinary restoration.
  bool failed_closed_ = false;
  /// Indicate successful initial selection until finalization or transfer.
  bool valid_ = false;
};
}  // namespace mmltk::frameworks::gpu
