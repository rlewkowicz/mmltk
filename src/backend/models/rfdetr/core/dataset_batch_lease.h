#pragma once
#include <cstddef>
#include <cstdint>
#include <cuda_runtime_api.h>
#include <exception>
#include <memory>
#include <optional>
#include <stdexcept>
#include <utility>
#include "backend/data/loading/dataset_loader.h"
#include "backend/ml/runtime/backend_factory.h"
#include "frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include "frameworks/gpu/cuda/cuda_error.h"

namespace mmltk::backend::models::rfdetr {
/// Guards one dataset checkout through CUDA stream handoff, release and terminal failure recovery.
class DatasetBatchLease final {
public:
  /// Reserves room for the compiled stream and one simultaneous checked-out batch.
  static constexpr std::size_t kSourceRetirementCapacity = 2U;

  /// Requires both owners and reserves terminal retirement capacity before accepting a checkout.
  DatasetBatchLease(std::shared_ptr<mmltk::backend::data::DatasetLoader> loader,
                    std::shared_ptr<mmltk::frameworks::gpu::TerminalCudaRetirementOwner> retirement)
      : retirement_(std::move(retirement)), loader_(std::move(loader)) {
    if (!retirement_ || !loader_)
      throw std::invalid_argument("prediction batch custody is unavailable");
    auto lease = retirement_->Reserve();
    if (!lease)
      throw std::runtime_error("prediction source retirement admission failed");
    retirement_lease_ = std::move(*lease);
  }

  /// Takes custody of a batch and terminates if another batch is outstanding or the loader is
  /// absent.
  void Adopt(mmltk::backend::data::Batch batch) noexcept {
    if (active_ || !loader_)
      std::terminate();
    batch_ = std::move(batch);
    active_ = true;
  }

  /// Orders the first consumer, including stream zero, after the producer and rejects inactive or
  /// repeated handoffs.
  void Handoff(std::uintptr_t stream) {
    if (!active_ || stream_)
      throw std::logic_error("invalid dataset batch stream handoff");
    loader_->handoff_batch(batch_, reinterpret_cast<void*>(stream));
    // Even stream zero is a consumer once its producer dependency is established.
    stream_ = stream;
  }

  /// Switches release to an already ordered downstream stream after a successful producer handoff.
  void AdoptOrderedConsumer(std::uintptr_t stream) {
    if (!active_ || !stream_)
      throw std::logic_error("dataset batch has no producer handoff");
    stream_ = stream;
  }

  /// Borrows the active batch only for the loader that admitted it.
  [[nodiscard]] const mmltk::backend::data::Batch& batch(
      const mmltk::backend::data::DatasetLoader& loader) const {
    if (!active_ || loader_.get() != &loader)
      throw std::logic_error("dataset checkout does not belong to the admitted loader");
    return batch_;
  }

  /// Stops the retained loader’s workers when present without surrendering batch custody.
  void StopWorkers() {
    if (loader_)
      loader_->stop_workers();
  }

  /// Attempts to release an active batch and suppresses exceptions after failure handling.
  ~DatasetBatchLease() noexcept {
    if (active_) {
      try {
        Release();
      } catch (...) {
      }
    }
  }

  /// Transfers checkout and retirement responsibility while disarming the source.
  DatasetBatchLease(DatasetBatchLease&& other) noexcept
      : retirement_(std::move(other.retirement_)),
        retirement_lease_(std::move(other.retirement_lease_)),
        loader_(std::move(other.loader_)),
        batch_(std::move(other.batch_)),
        stream_(std::exchange(other.stream_, std::nullopt)),
        active_(std::exchange(other.active_, false)) {}

  /// Forbids a second lease from owning the same checkout.
  DatasetBatchLease(const DatasetBatchLease&) = delete;
  /// Prevents copy assignment from duplicating batch release responsibility.
  DatasetBatchLease& operator=(const DatasetBatchLease&) = delete;

  /// Returns an active checkout on its last consumer stream and retires failed releases before
  /// propagating a CUDA error.
  void Release() {
    if (!active_)
      return;
    try {
      if (stream_)
        loader_->release_batch(batch_, reinterpret_cast<void*>(*stream_));
      else
        loader_->release_batch(batch_);
    } catch (const mmltk::frameworks::gpu::CudaError& error) {
      Retire(error.status());
      throw mmltk::backend::ml::runtime::CudaOperationError{error.status(), error.what()};
    } catch (const mmltk::backend::ml::runtime::CudaOperationError& error) {
      Retire(static_cast<cudaError_t>(error.status()));
      throw;
    } catch (const std::exception& error) {
      Retire(cudaErrorUnknown);
      throw mmltk::backend::ml::runtime::CudaOperationError{cudaErrorUnknown, error.what()};
    } catch (...) {
      Retire(cudaErrorUnknown);
      throw mmltk::backend::ml::runtime::CudaOperationError{cudaErrorUnknown,
                                                            "prediction dataset source release"};
    }
    active_ = false;
    stream_.reset();
  }

private:
  /// Stops workers and transfers intact failed storage to terminal custody with the CUDA status.
  void Retire(cudaError_t status) noexcept {
    // Keep the checked-out storage intact and stop its CPU workers before
    // transferring custody to the terminal owner.
    try {
      StopWorkers();
    } catch (...) {
    }
    active_ = false;
    std::move(retirement_lease_)
        .Install(mmltk::frameworks::gpu::TerminalCudaCustody::Share(std::move(loader_)), status);
  }

  /// Keeps the terminal storage owner alive through checkout completion.
  std::shared_ptr<mmltk::frameworks::gpu::TerminalCudaRetirementOwner> retirement_;
  /// Keeps failure capacity reserved until the lease is destroyed or the loader transfers to
  /// terminal custody.
  mmltk::frameworks::gpu::TerminalCudaRetirementLease retirement_lease_;
  /// Keeps the originating dataset loader available for handoff and return.
  std::shared_ptr<mmltk::backend::data::DatasetLoader> loader_;
  /// Owns checked-out storage while the lease is active.
  mmltk::backend::data::Batch batch_{};
  /// Records the latest ordered consumer and distinguishes stream zero from no handoff.
  std::optional<std::uintptr_t> stream_;
  /// Marks an outstanding adoption still requiring release or retirement.
  bool active_ = false;
};
}  // namespace mmltk::backend::models::rfdetr
