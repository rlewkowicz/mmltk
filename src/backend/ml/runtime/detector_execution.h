#pragma once
#include <algorithm>
#include <cstdint>
namespace mmltk::backend::ml::runtime {
struct DetectorExecution final {
 std::uint64_t begin_ns{}, end_ns{};
 [[nodiscard]] bool valid() const noexcept { return begin_ns && end_ns >= begin_ns; }
 // Crop lanes can overlap. A frame spans the earliest detector start through
 // the final physical detector completion, independent of settlement order.
 bool include(DetectorExecution crop) noexcept {
  if (!crop.valid()) return false;
  begin_ns = begin_ns ? std::min(begin_ns, crop.begin_ns) : crop.begin_ns;
  end_ns = std::max(end_ns, crop.end_ns);
  return true;
 }
 // Stream-ordered host-clock observations. The lane owns storage until physical settlement.
 static void Stamp(std::uintptr_t stream, std::uint64_t& destination) noexcept;
};
}  // namespace mmltk::backend::ml::runtime
