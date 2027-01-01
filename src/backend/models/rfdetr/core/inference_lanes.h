#pragma once
#include <cstddef>
#include <memory>
#include "backend/ml/runtime/backend_factory.h"

namespace mmltk::backend::models::rfdetr {
/// Run forwards on independent streams while delivering results in admission order.
/// Release source storage after its last read, independently of result delivery.
class InferenceLanes final {
public:
  /// Allocate streams and completion events for a nonnegative device and positive capacity.
  InferenceLanes(int device, std::size_t capacity);
  /// Close the pool, retaining CUDA custody if completion or release cannot be proven.
  ~InferenceLanes();
  /// Keep stream retirement and result delivery under one owner.
  InferenceLanes(const InferenceLanes&) = delete;
  /// Prevent replacing a pool while forward or delivery work may still be queued.
  InferenceLanes& operator=(const InferenceLanes&) = delete;

  /// Maximum batches that can remain admitted at the same time.
  [[nodiscard]] std::size_t capacity() const noexcept;
  /// Number of admitted batches awaiting release, including incomplete submissions.
  [[nodiscard]] std::size_t pending() const noexcept;

  /// Reduce an open, idle pool to a positive capacity. Growth requires a new pool.
  void RestrictCapacity(std::size_t capacity);
  /// Borrow the stream for an existing lane while the pool remains open.
  [[nodiscard]] mmltk::backend::ml::runtime::BorrowedCommandStream stream(std::size_t lane) const;

  /// Reserve the next lane or throw when the pool is full or closed.
  [[nodiscard]] std::size_t Admit();

  /// Order the lane after all source writes already queued on the producer stream.
  void WaitSource(std::size_t lane, mmltk::backend::ml::runtime::BorrowedCommandStream producer);

  /// Wait for the last borrowed input read before forward execution. An optional decoder
  /// stream waits on the same event before reusing its source pixels.
  void ReleaseSource(std::size_t lane,
                     mmltk::backend::ml::runtime::BorrowedCommandStream producer = {});

  /// Record the forward completion point after enqueuing all work needed for delivery.
  void Submitted(std::size_t lane);

  /// Wait for the oldest submitted forward and return its lane without releasing it.
  /// An empty queue or an incomplete oldest submission is an error.
  [[nodiscard]] std::size_t WaitOldest();

  /// Wait for any later receiver copies and deferred mask reads before recycling the oldest lane.
  void ReleaseOldest();

  /// Synchronize every lane, including partial submissions and work queued by receivers.
  /// Clear pending admissions on success and retain state on failure.
  [[nodiscard]] mmltk::backend::ml::runtime::RuntimeStatus Drain() noexcept;

  /// Drain and release all lane resources. Repeated successful closes are harmless.
  [[nodiscard]] mmltk::backend::ml::runtime::RuntimeStatus Close() noexcept;

private:
  /// Transfer retained state to terminal CUDA custody when ordinary closure fails.
  void retire() noexcept;
  /// Stores lane streams, source and completion events, and the delivery cursor.
  struct State;
  /// Keeps the CUDA resources alive through normal shutdown or terminal retirement.
  std::shared_ptr<State> state_;
};
}  // namespace mmltk::backend::models::rfdetr
