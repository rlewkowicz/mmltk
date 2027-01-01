#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>

namespace mmltk::backend::ml::runtime {
/// Shares exact count storage across copies and requires settled GPU work before replacing the last
/// retained view.
class AnalysisValueCount final {
public:
  /// Start with a known zero count and no device allocation.
  AnalysisValueCount() = default;
  /// Share the count allocation even when the source expression is an rvalue.
  AnalysisValueCount(const AnalysisValueCount&) = default;
  /// Copy count state and custody, requiring settlement before dropping the previous final
  /// reference.
  AnalysisValueCount& operator=(const AnalysisValueCount&) = default;
  /// Restore known zero and release this view's pointers and shared custody.
  void Reset() noexcept;
  /// Publish a host count after rejecting values beyond the supplied capacity.
  void SetKnown(std::size_t value, std::size_t capacity);
  /// Require paired device and host addresses, shared custody and nonzero capacity for pending
  /// readback.
  void PublishPending(const std::int64_t* device, std::int64_t* host, std::shared_ptr<void> custody,
                      std::size_t capacity);
  /// After producer completion validate the known or pending count against capacity, retaining any
  /// device view and rejecting negative counts.
  void SettleAfterCompletion(std::size_t capacity);

  /// Return the known count or zero while pending, using the pending flag to distinguish these
  /// cases.
  [[nodiscard]] std::size_t value() const noexcept { return known_.value_or(0U); }

  /// Borrow the device counter address or return null for a purely host-known count.
  [[nodiscard]] const std::int64_t* device_view() const noexcept { return device_; }

  /// Check whether the host count still requires settlement.
  [[nodiscard]] bool pending() const noexcept { return !known_.has_value(); }

  /// Require both known zero and absence of a device count view.
  [[nodiscard]] bool empty() const noexcept { return known_ == 0U && device_ == nullptr; }

  /// Check the known bound and require positive capacity whenever a device view exists.
  [[nodiscard]] bool valid(std::size_t capacity) const noexcept;

private:
  friend struct CapturedAnalysis;
  /// Holds the host count only once it is known.
  std::optional<std::size_t> known_{0U};
  /// Borrows the device scalar that supplies the survivor count.
  const std::int64_t* device_ = nullptr;
  /// Borrows the host destination read only after the producer settles.
  std::int64_t* host_ = nullptr;
  /// Extends the lifetime of both count addresses across all copied views.
  std::shared_ptr<void> custody_;
};
}  // namespace mmltk::backend::ml::runtime
