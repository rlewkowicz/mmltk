#pragma once
#include <cstddef>
#include <cstdint>
#include <optional>
#include <utility>
#include <type_traits>
#include <stdexcept>
#include <vector>
#include "controller/contracts/application_boundary.h"
#include "controller/contracts/workspace/workspace_input.h"

namespace mmltk::controller {
/// Owner-synchronized FIFO with constant-time removal and reusable geometrically grown storage for
/// input and commands.
template <class Record>
class WorkspaceInputQueue final {
  static_assert(std::is_nothrow_move_constructible_v<Record> &&
                std::is_nothrow_move_assignable_v<Record>);

public:
  /// Append by move, doubling full storage or throwing if growth would exceed capacity.
  void Push(Record record) {
    if (size_ == storage_.size()) {
      if (storage_.size() > storage_.max_size() / 2U)
        throw std::length_error("Workspace input capacity is exhausted");
      std::vector<std::optional<Record>> grown(storage_.empty() ? 64U : storage_.size() * 2U);
      for (std::size_t index = 0U; index != size_; ++index)
        grown[index] = std::move(storage_[(head_ + index) % storage_.size()]);
      storage_.swap(grown);
      head_ = 0U;
    }
    storage_[(head_ + size_) % storage_.size()].emplace(std::move(record));
    ++size_;
  }

  /// Move out the oldest record or return empty in constant time.
  [[nodiscard]] std::optional<Record> Pop() {
    if (!size_)
      return std::nullopt;
    auto result = std::move(storage_[head_]);
    storage_[head_].reset();
    head_ = (head_ + 1U) % storage_.size();
    --size_;
    return result;
  }

  /// Destroy queued records while retaining capacity for later strokes.
  void Clear() noexcept {
    while (size_) {
      storage_[head_].reset();
      head_ = (head_ + 1U) % storage_.size();
      --size_;
    }
  }

  /// Check whether a pop would return no record.
  [[nodiscard]] bool empty() const noexcept { return size_ == 0U; }

  /// Count records waiting for domain processing.
  [[nodiscard]] std::size_t size() const noexcept { return size_; }

  /// Number of records that fit before reallocation.
  [[nodiscard]] std::size_t capacity() const noexcept { return storage_.size(); }

private:
  /// Reusable optional slots owning queued records.
  std::vector<std::optional<Record>> storage_;
  /// Circular index of the oldest occupied slot.
  std::size_t head_ = 0U;
  /// Number of occupied slots across wraparound.
  std::size_t size_ = 0U;
};

/// Consumes pointer records and retains button state even for passive workspaces without GPU
/// scheduling.
class WorkspaceInput final {
public:
  /// Install the new epoch, clear pointer state and return the previous peer.
  std::uint64_t SetPeer(std::uint64_t epoch) noexcept;

  /// Return the epoch required for subsequent mouse records.
  [[nodiscard]] std::uint64_t peer() const noexcept { return peer_; }

  /// Retain the event and update button state after rejecting supplied unavailability or invalid
  /// source and peer ownership.
  void Accept(WorkspaceMouse, PresentationSourceKind, const char* unavailable = nullptr);

  /// Borrow the last accepted mouse record until the next event or peer reset.
  [[nodiscard]] const std::optional<WorkspaceMouse>& latest() const noexcept { return latest_; }

  /// Check the button latch maintained by press, release and cancellation.
  [[nodiscard]] bool pressed(WorkspaceMouseButton button) const noexcept;

private:
  /// Application peer epoch owning current input.
  std::uint64_t peer_ = 0U;
  /// Pressed-button mask cleared by cancellation or peer replacement.
  std::uint8_t buttons_ = 0U;
  /// Last accepted event, absent after a peer reset.
  std::optional<WorkspaceMouse> latest_;
};
}  // namespace mmltk::controller
