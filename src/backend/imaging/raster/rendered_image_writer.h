#pragma once
#include <filesystem>
#include <functional>
#include <memory>
#include "frameworks/gpu/image/image_buffer.h"

namespace mmltk::backend::imaging::raster {
/// Own a reusable pinned image and one asynchronous file write. Only a completed PNG replaces the
/// destination. Write releases the source image after copying it. Flush publishes by atomic rename,
/// preserving prior files on failure.
class RenderedImageWriter final {
public:
  /// Encode four-channel pixels at an exclusive temporary path. The callback opens and closes the
  /// file and returns zero on failure.
  using PngEncoder = std::function<int(const char*, int, int, int, const void*, int)>;
  /// Bind the transfer context and optionally install a custom file encoder.
  explicit RenderedImageWriter(mmltk::frameworks::gpu::DeviceContext, PngEncoder = {});
  /// Wait for pending file work to finish. Use Flush to observe worker failures.
  ~RenderedImageWriter();
  /// Copy the first RGBA plane to pinned memory before returning, then encode on the file worker.
  /// Flush before submitting another write.
  void Write(mmltk::frameworks::gpu::BorrowedImageProductReadView, const std::filesystem::path&);
  /// Wait for atomic publication and return the completed path, an empty path when idle or
  /// propagate the worker error.
  [[nodiscard]] std::filesystem::path Flush();

private:
  struct Impl;
  /// Retain transfer storage and the worker until the pending write finishes.
  std::unique_ptr<Impl> impl_;
};
}  // namespace mmltk::backend::imaging::raster
