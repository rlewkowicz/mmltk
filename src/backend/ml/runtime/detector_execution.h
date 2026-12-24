#pragma once
#include <cstdint>
namespace mmltk::backend::ml::runtime {
struct DetectorExecution final {
 std::uint64_t begin_ns{}, end_ns{};
 // A correlated boundary keeps its native GPU observation alongside the
 // projected steady timestamp. Direct host observations have no GPU stamp.
 std::uint64_t gpu_begin_ns{}, gpu_end_ns{};
 [[nodiscard]] bool begin_estimated() const noexcept { return gpu_begin_ns != 0; }
 [[nodiscard]] bool end_estimated() const noexcept { return gpu_end_ns != 0; }
 [[nodiscard]] bool duration_estimated() const noexcept {
  if (!begin_estimated() && !end_estimated()) return false;
  // An interval across projections retains a measured duration only
  // when both ends share the same device-to-host offset.
  return !begin_estimated() || !end_estimated() || gpu_end_ns < gpu_begin_ns || gpu_end_ns - gpu_begin_ns != end_ns - begin_ns;
 }
 [[nodiscard]] bool valid() const noexcept { return begin_ns && end_ns >= begin_ns; }
 // Crop lanes can overlap. A frame spans the earliest detector start through
 // the final physical detector completion, independent of settlement order.
 bool include(DetectorExecution crop) noexcept {
  if (!crop.valid()) return false;
  if (!begin_ns || crop.begin_ns < begin_ns || (crop.begin_ns == begin_ns && crop.gpu_begin_ns > gpu_begin_ns)) {
   begin_ns = crop.begin_ns;
   gpu_begin_ns = crop.gpu_begin_ns;
  }
  if (crop.end_ns > end_ns || (crop.end_ns == end_ns && crop.gpu_end_ns > gpu_end_ns)) {
   end_ns = crop.end_ns;
   gpu_end_ns = crop.gpu_end_ns;
  }
  return true;
 }
 // A settled GPU clock sample and a host sample immediately following
 // it put device intervals on the same steady timeline. Project both
 // boundaries with one offset so callback latency never changes duration.
 [[nodiscard]] static DetectorExecution Correlate(std::uint64_t start, std::uint64_t finish, std::uint64_t device, std::uint64_t host) noexcept {
  if (!start || finish < start || device < finish || host <= device - start) return {};
  return {host - (device - start), host - (device - finish), start, finish};
 }
 // Stream-ordered host-clock observations. The lane owns storage until physical settlement.
 static void Stamp(std::uintptr_t stream, std::uint64_t& destination) noexcept;
};
}  // namespace mmltk::backend::ml::runtime
