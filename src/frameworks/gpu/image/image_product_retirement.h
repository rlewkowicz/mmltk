#pragma once
#include <cstddef>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include "image_types.h"

namespace mmltk::frameworks::gpu {
/// Count outstanding product and display owners and aggregate their cleanup outcomes.
class ImageProductRetirement final {
public:
  /// Start retirement and report completion only after every release has been confirmed safe.
  [[nodiscard]] ImageStreamSettlement Retire() noexcept;
  /// Retrieve the accumulated cleanup exceptions under lock.
  [[nodiscard]] std::exception_ptr failure() const noexcept;
  /// Detect any reported release whose physical completion remains unproved.
  [[nodiscard]] bool unsafe() const noexcept;
  /// Replace the wake callback and immediately check whether retirement can be observed.
  void SetRetirementSink(std::shared_ptr<const std::function<void()>>) noexcept;

private:
  /// Register another physical owner whose cleanup must be reported.
  void Acquire() noexcept;
  /// Account for one release, retain failures and wake the retirement observer when appropriate.
  void Released(ImageStreamSettlement) noexcept;
  /// Invoke the sink outside the lock when retirement finishes or becomes unsafe.
  void Notify() const noexcept;
  /// Protect lifetime counts, accumulated results and sink replacement.
  mutable std::mutex mutex_;
  /// Outstanding product or workspace cleanup reports.
  std::size_t live_ = 0U;
  /// Indicate that the runtime has started observing final cleanup.
  bool retired_ = false;
  /// Latch any unproved completion even after all owners report release.
  bool unsafe_ = false;
  /// Ordered aggregate of reported cleanup errors.
  std::exception_ptr failure_;
  /// Shared wake callback retained across notification outside the accounting lock.
  std::shared_ptr<const std::function<void()>> sink_;
  friend class ImageProductBuffer;
  friend class ImageWorkspace;
};
}  // namespace mmltk::frameworks::gpu
