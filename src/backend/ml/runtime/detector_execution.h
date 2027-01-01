#pragma once
#include <cstdint>

namespace mmltk::backend::ml::runtime {
/// Records detector boundaries on a steady host timeline with optional native GPU observations.
struct DetectorExecution final {
  /// Gives the first detector start in steady-clock nanoseconds.
  std::uint64_t begin_ns{};
  /// Gives the final physical detector completion in steady-clock nanoseconds.
  std::uint64_t end_ns{};
  /// Preserves the original device start timestamp or zero for direct host timing.
  std::uint64_t gpu_begin_ns{};
  /// Preserves the original device finish timestamp or zero for direct host timing.
  std::uint64_t gpu_end_ns{};

  /// Identify a start projected from the GPU clock.
  [[nodiscard]] bool begin_estimated() const noexcept { return gpu_begin_ns != 0; }

  /// Identify an end projected from the GPU clock.
  [[nodiscard]] bool end_estimated() const noexcept { return gpu_end_ns != 0; }

  /// Flag mixed or inconsistent clock projections whose difference no longer preserves a measured
  /// interval.
  [[nodiscard]] bool duration_estimated() const noexcept {
    if (!begin_estimated() && !end_estimated())
      return false;
    // An interval across projections retains a measured duration only
    // when both ends share the same device-to-host offset.
    return !begin_estimated() || !end_estimated() || gpu_end_ns < gpu_begin_ns ||
           gpu_end_ns - gpu_begin_ns != end_ns - begin_ns;
  }

  /// Require a nonzero start and a finish no earlier than the start.
  [[nodiscard]] bool valid() const noexcept { return begin_ns && end_ns >= begin_ns; }

  /// Expand to cover a valid crop's interval regardless of settlement order, rejecting invalid
  /// measurements. Overlapping detector lanes contribute the earliest start and latest physical
  /// completion.
  bool include(DetectorExecution crop) noexcept {
    if (!crop.valid())
      return false;
    if (!begin_ns || crop.begin_ns < begin_ns ||
        (crop.begin_ns == begin_ns && crop.gpu_begin_ns > gpu_begin_ns)) {
      begin_ns = crop.begin_ns;
      gpu_begin_ns = crop.gpu_begin_ns;
    }
    if (crop.end_ns > end_ns || (crop.end_ns == end_ns && crop.gpu_end_ns > gpu_end_ns)) {
      end_ns = crop.end_ns;
      gpu_end_ns = crop.gpu_end_ns;
    }
    return true;
  }

  /// Project ordered GPU boundaries through a single settled device and host clock pair or return
  /// an empty interval. The shared offset preserves duration despite callback latency.
  [[nodiscard]] static DetectorExecution Correlate(std::uint64_t start, std::uint64_t finish,
                                                   std::uint64_t device,
                                                   std::uint64_t host) noexcept {
    if (!start || finish < start || device < finish || host <= device - start)
      return {};
    return {host - (device - start), host - (device - finish), start, finish};
  }

  /// Queue a steady-clock timestamp into storage retained through settlement, leaving zero if the
  /// callback cannot be scheduled.
  static void Stamp(std::uintptr_t stream, std::uint64_t& destination) noexcept;
};
}  // namespace mmltk::backend::ml::runtime
