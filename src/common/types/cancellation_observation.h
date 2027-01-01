#pragma once
#include <atomic>

namespace mmltk::common::concurrency {

/// Observe a live cancellation source without allocating or acquiring ownership.
/// Keep the source alive at a stable address for every use of this view and its copies.
class CancellationObservation final {
public:
  /// Create a view that never requests cancellation and has no descriptor.
  constexpr CancellationObservation() noexcept = default;

  /// Borrow the source's current wait descriptor, or return -1 when unavailable.
  /// Keep the source and its descriptor valid throughout any wait.
  [[nodiscard]] int descriptor() const noexcept { return descriptor_ ? descriptor_(source_) : -1; }

  /// Query the source at the time of the call. An empty view returns false.
  [[nodiscard]] bool requested() const noexcept { return observe_ != nullptr && observe_(source_); }

  /// Borrow a flag for a relaxed load on each request check. This supplies no wait
  /// descriptor and establishes no ordering for other data.
  [[nodiscard]] static CancellationObservation Atomic(const std::atomic<bool>& source) noexcept {
    return {&source, [](const void* value) noexcept {
              return static_cast<const std::atomic<bool>*>(value)->load(std::memory_order_relaxed);
            }};
  }

  /// Reject temporary flags whose lifetime would end after constructing the view.
  static CancellationObservation Atomic(const std::atomic<bool>&&) = delete;

  /// Borrow a source with a const cancelled() query and an optional descriptor() accessor.
  /// Both calls run on the observing thread and must be safe there without throwing.
  template <class Source>
  [[nodiscard]] static CancellationObservation Borrow(const Source& source) noexcept {
    return {
      &source,
      [](const void* value) noexcept { return static_cast<const Source*>(value)->cancelled(); },
      [](const void* value) noexcept {
        if constexpr (requires { static_cast<const Source*>(value)->descriptor(); })
          return static_cast<const Source*>(value)->descriptor();
        else
          return -1;
      }};
  }

  /// Reject temporary sources so the stored address cannot immediately dangle.
  template <class Source>
  static CancellationObservation Borrow(const Source&&) = delete;

private:
  /// Read the cancellation state through the erased source address.
  using Observer = bool (*)(const void*) noexcept;
  /// Recover a borrowed wait descriptor from the same source.
  using Descriptor = int (*)(const void*) noexcept;

  /// Bind the source address to its matching queries. Omit the descriptor query
  /// for a source that supports only direct checks.
  constexpr CancellationObservation(const void* source, const Observer observe,
                                    const Descriptor descriptor_source = nullptr) noexcept
      : source_(source), observe_(observe), descriptor_(descriptor_source) {}

  /// Address borrowed from the factory argument for the lifetime of all observations.
  const void* source_ = nullptr;
  /// Cancellation query for the concrete source type, absent on the empty view.
  Observer observe_ = nullptr;
  /// Optional wait-handle query. A source without a descriptor yields -1.
  Descriptor descriptor_ = nullptr;
};

static_assert(sizeof(CancellationObservation) == sizeof(void*) * 3U);
}  // namespace mmltk::common::concurrency
