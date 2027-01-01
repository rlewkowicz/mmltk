#pragma once
#include "common/io/scoped_fd.h"

namespace mmltk::frameworks::gpu::detail {
// The unread notification remains latched for the entire admitted lifetime.
/// Latches exporter changes for the entire lifetime of an admitted DMA receipt.
class DmaReceiptWatch final {
public:
  /// Watches the named path without following symlinks and throws on enrollment failure.
  explicit DmaReceiptWatch(const char* path);
  /// Checks without blocking or consuming notifications and treats polling errors as changes.
  [[nodiscard]] bool changed() const noexcept;

  /// Borrows the inotify descriptor for integration with an external wait.
  [[nodiscard]] int descriptor() const noexcept { return changes_.get(); }

private:
  /// Owns the unread change queue until the admission ends.
  common::io::ScopedFd changes_;
};
}  // namespace mmltk::frameworks::gpu::detail
