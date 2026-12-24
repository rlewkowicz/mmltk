#pragma once
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <stdexcept>
#include <utility>
#include "src/backend/data/loading/dataset_loader.h"
#include "src/backend/ml/runtime/backend_factory.h"
#include "src/frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include "src/frameworks/gpu/cuda/cuda_error.h"
namespace mmltk::backend::models::rfdetr {
class DatasetBatchLease final {
public:
 // One compiled stream and one checked-out batch transaction coexist.
 static constexpr std::size_t kSourceRetirementCapacity = 2U;
 DatasetBatchLease(std::shared_ptr<mmltk::backend::data::DatasetLoader> loader, std::shared_ptr<mmltk::frameworks::gpu::TerminalCudaRetirementOwner> retirement)
     : retirement_(std::move(retirement)), loader_(std::move(loader)) {
  if (!retirement_ || !loader_) throw std::invalid_argument("prediction batch custody is unavailable");
  auto lease = retirement_->Reserve();
  if (!lease) throw std::runtime_error("prediction source retirement admission failed");
  retirement_lease_ = std::move(*lease);
 }
 void Adopt(mmltk::backend::data::Batch batch) noexcept {
  if (active_ || !loader_) std::terminate();
  batch_ = std::move(batch);
  active_ = true;
 }
 void Handoff(std::uintptr_t stream) {
  if (!active_ || stream_) throw std::logic_error("invalid dataset batch stream handoff");
  loader_->handoff_batch(batch_, reinterpret_cast<void*>(stream));
  // Even stream zero is a consumer once its producer dependency is established.
  stream_ = stream;
 }
 // The augmenter has already ordered this stream after the original consumer.
 void AdoptOrderedConsumer(std::uintptr_t stream) {
  if (!active_ || !stream_) throw std::logic_error("dataset batch has no producer handoff");
  stream_ = stream;
 }
 [[nodiscard]] const mmltk::backend::data::Batch& batch(const mmltk::backend::data::DatasetLoader& loader) const {
  if (!active_ || loader_.get() != &loader) throw std::logic_error("dataset checkout does not belong to the admitted loader");
  return batch_;
 }
 void StopWorkers() {
  if (loader_) loader_->stop_workers();
 }
 ~DatasetBatchLease() noexcept {
  if (active_) {
   try {
    Release();
   } catch (...) {}
  }
 }
 DatasetBatchLease(DatasetBatchLease&& other) noexcept
     : retirement_(std::move(other.retirement_)),
       retirement_lease_(std::move(other.retirement_lease_)),
       loader_(std::move(other.loader_)),
       batch_(std::move(other.batch_)),
       stream_(std::exchange(other.stream_, std::nullopt)),
       active_(std::exchange(other.active_, false)) {}
 DatasetBatchLease(const DatasetBatchLease&) = delete;
 DatasetBatchLease& operator=(const DatasetBatchLease&) = delete;
 void Release() {
  if (!active_) return;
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
   throw mmltk::backend::ml::runtime::CudaOperationError{cudaErrorUnknown, "prediction dataset source release"};
  }
  active_ = false;
  stream_.reset();
 }

private:
 void Retire(cudaError_t status) noexcept {
  // Keep the checked-out storage intact and stop its CPU workers before
  // transferring custody to the terminal owner.
  try {
   StopWorkers();
  } catch (...) {}
  active_ = false;
  std::move(retirement_lease_).Install(mmltk::frameworks::gpu::TerminalCudaCustody::Share(std::move(loader_)), status);
 }
 std::shared_ptr<mmltk::frameworks::gpu::TerminalCudaRetirementOwner> retirement_;
 mmltk::frameworks::gpu::TerminalCudaRetirementLease retirement_lease_;
 std::shared_ptr<mmltk::backend::data::DatasetLoader> loader_;
 mmltk::backend::data::Batch batch_{};
 std::optional<std::uintptr_t> stream_;
 bool active_ = false;
};
}  // namespace mmltk::backend::models::rfdetr
