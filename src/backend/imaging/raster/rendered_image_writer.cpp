#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "rendered_image_writer.h"
#include "src/common/io/checked_png.h"
#include "src/frameworks/gpu/memory/pinned_host_buffer.h"
#include "src/frameworks/gpu/cuda/cuda_error.h"
#include "src/common/concurrency/worker_pool.h"
#include <cuda_runtime.h>
#include <cerrno>
#include <cstdlib>
#include <fcntl.h>
#include <unistd.h>
#include <exception>
#include <future>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
namespace mmltk::backend::imaging::raster {
namespace {
using FileStream = std::unique_ptr<std::FILE, decltype([](std::FILE* file) noexcept { std::fclose(file); })>;
// A PNG attempt owns one exclusive sibling and its open stream. No fixed
// staging entry is opened, followed, truncated, or removed.
class PngStagingFile final {
public:
 explicit PngStagingFile(const std::filesystem::path& destination) : path_(destination.string() + ".partial.XXXXXX") {
  const int descriptor = mkostemp(path_.data(), O_CLOEXEC);
  if (descriptor < 0) throw std::system_error(errno, std::generic_category(), "create staging file for rendered PNG: " + destination.string());
  file_.reset(fdopen(descriptor, "wb"));
  if (!file_) {
   const int error = errno;
   close(descriptor);
   unlink(path_.c_str());
   throw std::system_error(error, std::generic_category(), "open staging stream for rendered PNG: " + destination.string());
  }
 }
 ~PngStagingFile() {
  file_.reset();
  if (!path_.empty()) unlink(path_.c_str());
 }
 PngStagingFile(const PngStagingFile&) = delete;
 PngStagingFile& operator=(const PngStagingFile&) = delete;
 void Encode(const RenderedImageWriter::PngEncoder& encoder, const std::filesystem::path& destination, int width, int height, const void* pixels, int stride) {
  if (encoder) {
   // The optional encoder owns opening/closing this attempt's exclusive path.
   if (std::fclose(file_.release()) != 0) throw std::system_error(errno, std::generic_category(), "close staging stream for rendered PNG: " + destination.string());
   if (encoder(path_.c_str(), width, height, 4, pixels, stride) == 0) throw std::runtime_error("failed to write rendered PNG: " + destination.string());
  } else {
   common::io::write_png_stream(file_.release(), destination.c_str(), width, height, 4, pixels, stride);
  }
 }
 void Publish(const std::filesystem::path& destination) {
  std::filesystem::rename(path_, destination);
  path_.clear();
 }

private:
 std::string path_;
 FileStream file_;
};
}  // namespace
using mmltk::frameworks::gpu::ensure_cuda_ok;
struct RenderedImageWriter::Impl final {
 explicit Impl(mmltk::frameworks::gpu::DeviceContext owner, PngEncoder encoder) : context(std::move(owner)), stream(context), encode(std::move(encoder)) {
  context.Bind();
  pinned = mmltk::frameworks::gpu::PinnedHostBuffer::ForCurrentDevice();
 }
 mmltk::frameworks::gpu::DeviceContext context;
 mmltk::frameworks::gpu::ImageStream stream;
 std::unique_ptr<mmltk::frameworks::gpu::PinnedHostBuffer> pinned;
 PngEncoder encode;
 mmltk::common::concurrency::WorkerPool pool{1, {}, "samplewrite"};
 std::future<std::filesystem::path> future;
};
RenderedImageWriter::RenderedImageWriter(mmltk::frameworks::gpu::DeviceContext context, PngEncoder encoder) : impl_(std::make_unique<Impl>(std::move(context), std::move(encoder))) {}
RenderedImageWriter::~RenderedImageWriter() { impl_->pool.wait_idle(); }
void RenderedImageWriter::Write(mmltk::frameworks::gpu::BorrowedImageProductReadView image, const std::filesystem::path& destination) {
 if (impl_->future.valid()) throw std::logic_error("previous rendered image write has not been settled");
 if (!image.valid() || !image.plane(0).UsesContext(impl_->context)) throw std::invalid_argument("rendered image context is invalid");
 const auto plane = image.plane(0).plane();
 const auto width = plane.descriptor.width, height = plane.descriptor.height;
 common::io::validate_png_extent(width, height, 4U, 0U, destination.c_str());
 impl_->context.Bind();
 const auto pitch = static_cast<std::size_t>(width) * 4U;
 impl_->pinned->ensure_bytes(pitch * height);
 try {
  impl_->stream.Await(image);
  ensure_cuda_ok(cudaMemcpy2DAsync(impl_->pinned->data(), pitch, reinterpret_cast<const void*>(plane.data), plane.descriptor.pitch_bytes, pitch, height, cudaMemcpyDeviceToHost,
                  reinterpret_cast<cudaStream_t>(impl_->stream.native_handle())),
   "copy rendered image for PNG");
  impl_->stream.Synchronize();
 } catch (...) { impl_->stream.RethrowAfterSettlement(std::current_exception()); }
 // No borrowed source or CUDA API reaches the file worker.
 impl_->future = impl_->pool.enqueue([owner = impl_.get(), destination, width, height, pitch] {
  std::filesystem::create_directories(destination.parent_path());
  PngStagingFile staging(destination);
  staging.Encode(owner->encode, destination, static_cast<int>(width), static_cast<int>(height), owner->pinned->data(), static_cast<int>(pitch));
  staging.Publish(destination);
  return destination;
 });
}
std::filesystem::path RenderedImageWriter::Flush() { return impl_->future.valid() ? impl_->future.get() : std::filesystem::path{}; }
}  // namespace mmltk::backend::imaging::raster
