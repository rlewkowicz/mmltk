#ifndef _GNU_SOURCE
/// Enable GNU stream and descriptor declarations before including system headers.
#define _GNU_SOURCE
#endif
#include "rendered_image_writer.h"
#include "common/io/checked_png.h"
#include "common/io/file_memory.h"
#include "frameworks/gpu/memory/pinned_host_buffer.h"
#include "frameworks/gpu/cuda/cuda_error.h"
#include "common/concurrency/worker_pool.h"
#include <cuda_runtime.h>
#include <cerrno>
#include <exception>
#include <future>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>

namespace mmltk::backend::imaging::raster {
namespace {
/// Own a file stream and close it on scope exit unless explicitly transferred.
using FileStream =
    std::unique_ptr<std::FILE, decltype([](std::FILE* file) noexcept { std::fclose(file); })>;

/// Own a unique staging sibling and its open stream for one PNG attempt. A failed attempt removes
/// only the sibling it created.
class PngStagingFile final {
public:
  /// Create an exclusive sibling and open it for binary writing, throwing on either failure.
  explicit PngStagingFile(const std::filesystem::path& destination)
      : output_(destination.string() + ".partial.XXXXXX") {
    if (output_.error())
      throw std::system_error(output_.error(), std::generic_category(),
                              "create staging file for rendered PNG: " + destination.string());
    file_.reset(output_.open_stream("wb"));
    if (!file_) {
      const int error = errno;
      throw std::system_error(error, std::generic_category(),
                              "open staging stream for rendered PNG: " + destination.string());
    }
  }

  /// Forbid duplicate ownership of a staging path.
  PngStagingFile(const PngStagingFile&) = delete;
  /// Prevent reassignment of a pending publication.
  PngStagingFile& operator=(const PngStagingFile&) = delete;

  /// Write RGBA through the checked stream or let the custom encoder manage the staging path. A
  /// zero encoder result throws.
  void Encode(const RenderedImageWriter::PngEncoder& encoder,
              const std::filesystem::path& destination, int width, int height, const void* pixels,
              int stride) {
    if (encoder) {
      // The optional encoder owns opening/closing this attempt's exclusive path.
      if (std::fclose(file_.release()) != 0)
        throw std::system_error(errno, std::generic_category(),
                                "close staging stream for rendered PNG: " + destination.string());
      if (encoder(output_.path().c_str(), width, height, 4, pixels, stride) == 0)
        throw std::runtime_error("failed to write rendered PNG: " + destination.string());
    } else {
      common::io::write_png_stream(file_.release(), destination.c_str(), width, height, 4, pixels,
                                   stride);
    }
  }

  /// Rename the finished sibling over the destination and disarm staging cleanup.
  void Publish(const std::filesystem::path& destination) {
    std::filesystem::rename(output_.path(), destination);
    output_.keep();
  }

private:
  /// Retain the unique temporary entry until publication succeeds.
  common::io::ExclusiveOutput output_;
  /// Hold the open stream until encoding takes responsibility.
  FileStream file_;
};
}  // namespace

/// Turn failed device copies into contextual exceptions.
using mmltk::frameworks::gpu::ensure_cuda_ok;

/// Coordinate one pinned download with one asynchronous PNG write.
struct RenderedImageWriter::Impl final {
  /// Bind the device and create reusable pinned storage and a transfer stream.
  explicit Impl(mmltk::frameworks::gpu::DeviceContext owner, PngEncoder encoder)
      : context(std::move(owner)), stream(context), encode(std::move(encoder)) {
    context.Bind();
    pinned = mmltk::frameworks::gpu::PinnedHostBuffer::ForCurrentDevice();
  }

  /// Device owner checked against the borrowed input.
  mmltk::frameworks::gpu::DeviceContext context;
  /// Order producer completion before the image download.
  mmltk::frameworks::gpu::ImageStream stream;
  /// Retain packed host pixels until the file worker finishes.
  std::unique_ptr<mmltk::frameworks::gpu::PinnedHostBuffer> pinned;
  /// Optional caller-provided encoder used by the file worker.
  PngEncoder encode;
  /// Single worker receiving settled host bytes without CUDA or borrowed device access.
  mmltk::common::concurrency::WorkerPool pool{1, {}, "samplewrite"};
  /// Pending publication path or encoding exception delivered by Flush.
  std::future<std::filesystem::path> future;
};

RenderedImageWriter::RenderedImageWriter(mmltk::frameworks::gpu::DeviceContext context,
                                         PngEncoder encoder)
    : impl_(std::make_unique<Impl>(std::move(context), std::move(encoder))) {
}

RenderedImageWriter::~RenderedImageWriter() {
  impl_->pool.wait_idle();
}

void RenderedImageWriter::Write(mmltk::frameworks::gpu::BorrowedImageProductReadView image,
                                const std::filesystem::path& destination) {
  if (impl_->future.valid())
    throw std::logic_error("previous rendered image write has not been settled");
  if (!image.valid() || !image.plane(0).UsesContext(impl_->context))
    throw std::invalid_argument("rendered image context is invalid");
  const auto plane = image.plane(0).plane();
  const auto width = plane.descriptor.width, height = plane.descriptor.height;
  common::io::validate_png_extent(width, height, 4U, 0U, destination.c_str());
  impl_->context.Bind();
  const auto pitch = static_cast<std::size_t>(width) * 4U;
  impl_->pinned->ensure_bytes(pitch * height);
  try {
    impl_->stream.Await(image);
    ensure_cuda_ok(
        cudaMemcpy2DAsync(impl_->pinned->data(), pitch, reinterpret_cast<const void*>(plane.data),
                          plane.descriptor.pitch_bytes, pitch, height, cudaMemcpyDeviceToHost,
                          reinterpret_cast<cudaStream_t>(impl_->stream.native_handle())),
        "copy rendered image for PNG");
    impl_->stream.Synchronize();
  } catch (...) {
    impl_->stream.RethrowAfterSettlement(std::current_exception());
  }
  // No borrowed source or CUDA API reaches the file worker.
  impl_->future = impl_->pool.enqueue([owner = impl_.get(), destination, width, height, pitch] {
    std::filesystem::create_directories(destination.parent_path());
    PngStagingFile staging(destination);
    staging.Encode(owner->encode, destination, static_cast<int>(width), static_cast<int>(height),
                   owner->pinned->data(), static_cast<int>(pitch));
    staging.Publish(destination);
    return destination;
  });
}

std::filesystem::path RenderedImageWriter::Flush() {
  return impl_->future.valid() ? impl_->future.get() : std::filesystem::path{};
}
}  // namespace mmltk::backend::imaging::raster
