#include "live_drawing_storage.h"

namespace mmltk::backend::media::live {
/// Identifies pinned and device allocation facilities for packed drawing data.
namespace gpu = frameworks::gpu;

bool LiveDrawingIdentity::SameSource(
    const std::shared_ptr<const LiveDetectionCompletion>& value) const noexcept {
  return !source.owner_before(value) && !value.owner_before(source);
}

bool LiveDrawingIdentity::SameDecisions(
    const std::shared_ptr<const LiveFrameDecisions>& value) const noexcept {
  return !decisions.owner_before(value) && !value.owner_before(decisions);
}

gpu::PinnedHostBuffer& LiveDrawingStorage::Pinned() {
  if (!host_)
    host_ = gpu::PinnedHostBuffer::ForCurrentDevice();
  return *host_;
}

bool LiveDrawingStorage::Fits(std::size_t host_bytes, std::size_t device_bytes) const noexcept {
  return device_bytes <= capacity_ && host_bytes <= (host_ ? host_->capacity_bytes() : 0);
}

gpu::CudaReleaseReceipt LiveDrawingStorage::PrepareDevice(std::size_t bytes) noexcept {
  if (bytes <= capacity_)
    return {};
  return device_.ReplaceDeviceBytes(capacity_, bytes);
}

cudaError_t LiveDrawingStorage::Enqueue(std::size_t bytes, cudaStream_t stream) const noexcept {
  if (!bytes)
    return cudaSuccess;
  if (!Fits(bytes, bytes))
    return cudaErrorInvalidValue;
  return cudaMemcpyAsync(device_.active(), host_->data(), bytes, cudaMemcpyHostToDevice, stream);
}

cudaError_t LiveDrawingStorage::ReleaseHost() noexcept {
  return host_ ? static_cast<cudaError_t>(host_->ReleaseSettled()) : cudaSuccess;
}

cudaError_t LiveDrawingStorage::ReleaseDevice() noexcept {
  const auto receipt = device_.ReleaseAll(cudaFree);
  if (receipt.released())
    capacity_ = 0;
  return receipt.failure;
}
}  // namespace mmltk::backend::media::live
