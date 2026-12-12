#pragma once
#include <cstddef>
#include <array>
#include <atomic>
#include <cstdint>

namespace mmltk::backend::media::live::performance {
// The packaged performance fixture supplies this shared mapping before startup.
// Each window is armed once. Only the external owner reads sample storage,
// after the measured application has exited.
struct LiveMeasurement final {
 struct Samples {
  std::atomic<std::uint32_t> count{};
  std::array<std::uint64_t, 2048> ns{};
  void add(std::uint64_t value) noexcept {
   const auto index = count.fetch_add(1, std::memory_order_relaxed);
   if (index < ns.size()) ns[index] = value;
  }
 };
 struct Rectangles {
  std::atomic<std::uint64_t> bytes{}, count{};
  void add(std::size_t row_bytes, std::size_t rows) noexcept { bytes.fetch_add(row_bytes * rows, std::memory_order_relaxed); count.fetch_add(1, std::memory_order_relaxed); }
 };
 struct Window {
  std::uint64_t begin_ns{}, end_ns{};
  bool instrumented{};
  Samples source_to_gpu, arrival_to_display, estimated_arrival_to_display, source_to_display, estimated_source_to_display, provider_wall, detector;
  std::atomic<std::uint64_t> missing_source{}, invalid_source_clock{}, missing_display_source{}, invalid_display_clock{}, feedback_without_timestamp{}, lost_coverage{}, invalid_provider_clock{}, presented_analysis{}, estimated_analysis{}, discarded{}, hidden{}, unavailable_feedback{}, capture_dropped{}, ingress_dropped{}, model_dropped{}, ingress_allocations{}, ingress_peak{}, ingress_replaced{};
  Rectangles camera_h2d, screen_h2d, screen_d2d, receiver_clean, receiver_semantic;
 };
 static constexpr std::uint64_t signature = 0x4d4d4c544b4d5302ULL;
 std::uint64_t version = signature;
 std::atomic<bool> attached{};
 std::atomic<unsigned> published{}, selected{}; // one-based, zero outside a window
 std::array<Window, 8> windows{};
 [[nodiscard]] Window* at(std::uint64_t completed) noexcept {
  for (auto i = published.load(std::memory_order_acquire); i > 0; --i) {
   auto& w = windows[i - 1];
   if (completed >= w.begin_ns) return w.instrumented && completed < w.end_ns ? &w : nullptr;
  }
  return nullptr;
 }
 void lost(std::uint64_t first, std::uint64_t last) noexcept {
  if (!first || last < first) return;
  const auto count = published.load(std::memory_order_acquire);
  for (unsigned i = 0; i < count; ++i) {
   auto& w = windows[i];
   if (w.instrumented && first < w.end_ns && last >= w.begin_ns) ++w.lost_coverage;
  }
 }
 [[nodiscard]] static LiveMeasurement* configured() noexcept;
 [[nodiscard]] static Window* active() noexcept;
};
static_assert(std::atomic<std::uint64_t>::is_always_lock_free && std::atomic<unsigned>::is_always_lock_free && std::atomic<bool>::is_always_lock_free);
} // namespace mmltk::backend::media::live::performance
