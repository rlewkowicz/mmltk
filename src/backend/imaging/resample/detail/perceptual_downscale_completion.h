// SPDX-License-Identifier: MIT
// Private completion custody for the Öztireli/Gross perceptual downscaler.
#pragma once
#include <cuda.h>
#include <cuda_runtime_api.h>
#include <array>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <utility>

namespace mmltk::backend::imaging::resample::perceptual {
/// Distinguish driver lookups so expected argument errors can be separated from asynchronous
/// failures.
enum class AdmissionQuery : std::uint8_t {
  /// Check the active CUDA context, treating driver errors as device failures.
  Context,
  /// Inspect device pointer attributes and allow invalid-value rejections.
  Pointer,
  /// Locate the containing allocation, allowing an unrecognized address to fail admission.
  Range,
  /// Check stream ownership, allowing invalid handles to be rejected locally.
  Stream
};

/// Keep the original driver status alongside the logical result of a CUDA ownership check.
struct DriverAdmission {
  /// Untranslated result of the CUDA driver call.
  CUresult status = CUDA_SUCCESS;
  /// Whether a successful lookup meets the downscaler's requirements.
  bool valid = true;
  /// Origin of the status used to classify recoverable failures.
  AdmissionQuery query = AdmissionQuery::Context;

  /// Recognize invalid arguments, missing ranges, invalid streams and successful queries with
  /// unacceptable results.
  bool caller_rejection() const noexcept {
    if (status == CUDA_SUCCESS)
      return !valid;
    if (query == AdmissionQuery::Context)
      return false;
    if (status == CUDA_ERROR_INVALID_VALUE)
      return true;
    return (query == AdmissionQuery::Range && status == CUDA_ERROR_NOT_FOUND) ||
           (query == AdmissionQuery::Stream && status == CUDA_ERROR_INVALID_HANDLE);
  }

  /// Report driver errors outside the documented recoverable cases.
  bool physical_failure() const noexcept { return status != CUDA_SUCCESS && !caller_rejection(); }
};

/// Propagate an event creation failure without losing the CUDA runtime status.
class CompletionAllocationFailure final : public std::runtime_error {
public:
  /// Capture the failing event allocation status for the submitting owner.
  explicit CompletionAllocationFailure(cudaError_t status)
      : std::runtime_error("perceptual CUDA completion allocation failed"), status_(status) {}

  /// Retrieve the original CUDA error for reporting or retirement.
  cudaError_t status() const noexcept { return status_; }

  /// Treat only an out-of-memory result as recoverable here.
  bool physical_failure() const noexcept { return status_ != cudaErrorMemoryAllocation; }

private:
  /// Runtime code saved before any subsequent cleanup calls.
  cudaError_t status_;
};

/// Supply replaceable CUDA event and stream operations for tracking queued work.
struct CompletionApi {
  /// Allocate an event with timing disabled when a slot first needs one.
  decltype(&cudaEventCreateWithFlags) create = &cudaEventCreateWithFlags;
  /// Insert a completion marker after submitted work on its stream.
  decltype(&cudaEventRecord) record = &cudaEventRecord;
  /// Poll a recorded marker without blocking the host.
  decltype(&cudaEventQuery) query = &cudaEventQuery;
  /// Block until the recorded work finishes or CUDA reports an error.
  decltype(&cudaEventSynchronize) wait = &cudaEventSynchronize;
  /// Synchronize the issuing stream when a completion marker could not be recorded.
  decltype(&cudaStreamSynchronize) stream_wait = &cudaStreamSynchronize;
  /// Make another stream wait for the most recent submission.
  decltype(&cudaStreamWaitEvent) order = &cudaStreamWaitEvent;
  /// Dispose of a settled slot's CUDA event.
  decltype(&cudaEventDestroy) destroy = &cudaEventDestroy;
};

/// Retain the exact in-flight image accesses and events while the GPU owner manages workspace
/// retirement.
class CudaDownscaleCompletion final {
public:
  /// Associate a source and destination lifetime with their latest completion point on one stream.
  struct Submission {
    /// Reusable CUDA marker allocated before installing access owners.
    cudaEvent_t event = nullptr;
    /// Borrowed issuing stream used for recording and fallback synchronization.
    cudaStream_t stream = nullptr;
    /// Whether the two access owners still need protection.
    bool pending = false;
    /// Whether the current work has a successfully recorded event.
    bool recorded = false;
    /// Shared ownership keeping the submitted input readable until completion.
    std::shared_ptr<const void> source;
    /// Shared ownership keeping the output storage alive until writes settle.
    std::shared_ptr<const void> destination;
  };

  /// Start with sixteen empty slots and the supplied CUDA operations.
  explicit CudaDownscaleCompletion(CompletionApi api = {}) : api_(api) {}

  /// Keep each set of pending accesses under one completion owner.
  CudaDownscaleCompletion(const CudaDownscaleCompletion&) = delete;
  /// Prevent assignment from losing outstanding event handles.
  CudaDownscaleCompletion& operator=(const CudaDownscaleCompletion&) = delete;

  /// Require the issuer to poll pending work and handle failures first. Extend a matching stream
  /// and owner pair or reserve a slot, throwing on allocation failure or exhaustion.
  Submission& reserve(cudaStream_t stream, std::shared_ptr<const void> source,
                      std::shared_ptr<const void> destination) {
    for (auto& slot : slots_) {
      const auto same_owner = [](const auto& a, const auto& b) {
        return !a.owner_before(b) && !b.owner_before(a);
      };
      if (slot.pending && slot.stream == stream && same_owner(slot.source, source) &&
          same_owner(slot.destination, destination)) {
        // Repeated views of one batch aggregate extend its existing
        // exact completion boundary without another custody slot.
        slot.recorded = false;
        return slot;
      }
    }
    for (auto& slot : slots_) {
      if (slot.pending)
        continue;
      if (!slot.event) {
        const auto status = api_.create(&slot.event, cudaEventDisableTiming);
        if (status != cudaSuccess)
          throw CompletionAllocationFailure(status);
      }
      slot.source = std::move(source);
      slot.destination = std::move(destination);
      slot.stream = stream;
      slot.pending = true;
      slot.recorded = false;
      return slot;
    }
    throw std::runtime_error(
        "perceptual CUDA custody capacity reached; finish before submitting more images");
  }

  /// Queue a dependency on the latest marker when switching streams and return its CUDA status.
  cudaError_t order(const Submission& slot) noexcept {
    return latest_ && latest_stream_ != slot.stream ? api_.order(slot.stream, latest_, 0)
                                                    : cudaSuccess;
  }

  /// Record the slot's completion and update the ordering dependency only on success.
  cudaError_t record(Submission& slot) noexcept {
    const auto status = api_.record(slot.event, slot.stream);
    slot.recorded = status == cudaSuccess;
    if (slot.recorded) {
      latest_ = slot.event;
      latest_stream_ = slot.stream;
    }
    return status;
  }

  /// Poll or wait for pending work, releasing settled owners and stopping on the first CUDA
  /// failure.
  cudaError_t settle(bool wait) noexcept {
    for (auto& slot : slots_) {
      if (!slot.pending)
        continue;
      const auto status = slot.recorded
                              ? (wait ? api_.wait(slot.event) : api_.query(slot.event))
                              : (wait ? api_.stream_wait(slot.stream) : cudaErrorNotReady);
      if (status == cudaErrorNotReady && !wait)
        continue;
      if (status != cudaSuccess)
        return status;
      slot.pending = false;
      slot.recorded = false;
      slot.source.reset();
      slot.destination.reset();
    }
    return cudaSuccess;
  }

  /// Drop the cross-stream dependency without releasing any pending owners or markers.
  void forget_order() noexcept {
    latest_ = nullptr;
    latest_stream_ = nullptr;
  }

  /// Wait for pending accesses, then destroy allocated events, returning the first failure.
  cudaError_t release() noexcept {
    const auto status = settle(true);
    if (status != cudaSuccess)
      return status;
    for (auto& slot : slots_) {
      if (!slot.event)
        continue;
      const auto destroyed = api_.destroy(slot.event);
      if (destroyed != cudaSuccess)
        return destroyed;
      slot.event = nullptr;
    }
    forget_order();
    return cudaSuccess;
  }

private:
  /// Operations used for all event lifetimes and stream dependencies.
  CompletionApi api_;
  /// Space for sixteen distinct pending stream and owner combinations before a drain is required.
  std::array<Submission, 16> slots_{};
  /// Last successfully recorded marker for ordering workspace reuse.
  cudaEvent_t latest_ = nullptr;
  /// Stream of the latest marker, which already orders its own subsequent work.
  cudaStream_t latest_stream_ = nullptr;
};
}  // namespace mmltk::backend::imaging::resample::perceptual
