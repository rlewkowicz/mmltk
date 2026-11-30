#include "detail/live_raw_frame_cache.h"
#include "src/frameworks/gpu/memory/pinned_host_buffer.h"
#include <algorithm>
#include <mutex>
#include <utility>
namespace mmltk::backend::media::live {
struct LiveRawFrameCache::Readback {
 DeviceFrameLease input;
 std::size_t bytes{};
 cudaStream_t stream{};
 std::unique_ptr<gpu::PinnedHostBuffer> pinned = gpu::PinnedHostBuffer::ForCurrentDevice();
 std::atomic_bool complete{};
 std::mutex mutex;
 std::function<void()> ready;
};
LiveRawFrameCache::LiveRawFrameCache(std::uint32_t history, LivePhysicalCudaContext cuda, std::function<void()> ready)
    : cuda_(std::move(cuda)), history_(history), listener_(std::move(ready)) {}
LiveRawFrameCache::~LiveRawFrameCache() {
 if (!readback_) return;
 auto& read = *readback_;
 {
  std::lock_guard lock(read.mutex);
  read.ready = {};
 }
 auto scope = cuda_.scope();
 const auto status = !read.stream ? cudaSuccess : scope ? scope.Record(cudaStreamSynchronize(read.stream)) : scope.status();
 if (status != cudaSuccess) {
  std::move(*custody_).Install(gpu::TerminalCudaCustody::Share(std::move(readback_)), status);
  return;
 }
 static_cast<void>(scope.Record(static_cast<cudaError_t>(read.pinned->ReleaseSettled())));
 destroy_live_cuda_stream(scope, read.stream);
}
void LiveRawFrameCache::store(DeviceFrameLease input) {
 if (history_.empty()) return;
 history_[next_] = std::move(input);
 next_ = (next_ + 1) % history_.size();
}
void LiveRawFrameCache::clear() noexcept { std::ranges::fill(history_, DeviceFrameLease{}); }
bool LiveRawFrameCache::begin_raw_readback(LiveRawFrameReadbackWork work) {
 if (!work.valid() || (readback_ && readback_->input)) return false;
 if (!work.input) {
  auto found = std::ranges::find_if(history_, [&](const auto& input) { return input && input->frame == work.frame; });
  if (found == history_.end()) return false;
  work.input = *found;
 }
 const auto& input = *work.input;
 const std::size_t pitch = std::size_t(input.width) * 3;
 const auto bytes = pitch * input.height;
 if (work.destination_bytes < bytes) return false;
 auto scope = cuda_.scope();
 if (!scope) return false;
 if (!readback_) {
  retirement_ = std::make_unique<gpu::TerminalCudaRetirementOwner>(1);
  custody_ = gpu::ReserveTerminalCudaLease(*retirement_);
  readback_ = std::make_shared<Readback>();
  readback_->ready = listener_;
 }
 auto& read = *readback_;
 if (bytes > read.pinned->capacity_bytes() && scope.Record(static_cast<cudaError_t>(read.pinned->ReleaseSettled())) != cudaSuccess) return false;
 if (!read.pinned->try_ensure_bytes(bytes)) return false;
 if (!read.stream && scope.Record(cudaStreamCreateWithFlags(&read.stream, cudaStreamNonBlocking)) != cudaSuccess) return false;
 read.input = std::move(work.input);
 read.bytes = bytes;
 auto status = scope.Record(cudaStreamWaitEvent(read.stream, input.ready, 0));
 if (status == cudaSuccess) status = scope.Record(cudaMemcpy2DAsync(read.pinned->data(), pitch, reinterpret_cast<void*>(input.pixels), input.pitch_bytes, pitch, input.height, cudaMemcpyDeviceToHost, read.stream));
 if (status == cudaSuccess) status = scope.Record(cudaLaunchHostFunc(read.stream, ReadbackComplete, &read));
 if (status == cudaSuccess) return true;
 if (scope.Record(cudaStreamSynchronize(read.stream)) == cudaSuccess) read.input.reset();
 return false;
}
void CUDART_CB LiveRawFrameCache::ReadbackComplete(void* context) noexcept {
 auto& read = *static_cast<Readback*>(context);
 read.complete.store(true, std::memory_order_release);
 std::lock_guard lock(read.mutex);
 if (read.ready) read.ready();
}
std::optional<LiveRawFrameReadbackResult> LiveRawFrameCache::finish(bool success) noexcept {
 if (!readback_ || !readback_->input) return {};
 auto& read = *readback_;
 auto frame = read.input->frame;
 if (success) read.input.reset();
 return LiveRawFrameReadbackResult{frame, success ? static_cast<const std::uint8_t*>(read.pinned->data()) : nullptr, success ? read.bytes : 0, success};
}
std::optional<LiveRawFrameReadbackResult> LiveRawFrameCache::take_raw_readback_result() noexcept {
 return readback_ && readback_->complete.exchange(false, std::memory_order_acq_rel) ? finish(true) : std::nullopt;
}
std::optional<LiveRawFrameReadbackResult> LiveRawFrameCache::settle_raw_readback() noexcept {
 if (!readback_ || !readback_->input) return {};
 auto& read = *readback_;
 auto scope = cuda_.scope();
 const bool completed = scope && scope.Record(cudaStreamSynchronize(read.stream)) == cudaSuccess;
 read.complete.store(false, std::memory_order_release);
 return finish(completed);
}
}  // namespace mmltk::backend::media::live
