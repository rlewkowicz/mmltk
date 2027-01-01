#pragma once
#include <cstddef>
#include <cstdint>
#include "frameworks/reflection/reflected_field_policy.h"

namespace mmltk::backend::data::detail {
/// Report physical workspace occupancy and fragmentation at one observation point.
struct CompileArenaObservation {
  /// Sum allocated extents including alignment losses in bytes.
  std::uint64_t occupied_bytes = 0;
  /// Sum useful bytes requested by active leases.
  std::uint64_t requested_bytes = 0;
  /// Measure the difference between occupied and requested bytes.
  std::uint64_t alignment_loss = 0;
  /// Sum unused bytes in ordinary task regions.
  std::uint64_t ordinary_free_bytes = 0;
  /// Report the largest contiguous free ordinary block in bytes.
  std::uint64_t largest_ordinary_extent = 0;
  /// Count planned backing bytes outside registered regions.
  std::uint64_t unregistered_bytes = 0;
  /// Measure occupied capacity in class-protected completion windows.
  std::uint64_t completion_occupied = 0;
  /// Measure occupied capacity in shared source windows.
  std::uint64_t shared_occupied = 0;
  /// Count physical backing allocations, including exceptional storage once materialized.
  std::size_t backing_regions = 0;
  /// Count outstanding allocations across observed regions.
  std::size_t live_allocations = 0;
  /// Sum registered capacity available to ordinary task requests.
  std::uint64_t ordinary_capacity = 0;
  /// Bound any single ordinary allocation by the largest ordinary region.
  std::uint64_t largest_ordinary_capacity = 0;
  /// Count successful workspace lease acquisitions over the observation period.
  std::uint64_t lease_acquisitions = 0;
  /// Report the greatest number of allocations simultaneously active.
  std::uint64_t allocation_high_water = 0;
  /// Report the greatest total number of occupied bytes observed at once.
  std::uint64_t occupied_high_water = 0;
};
MMLTK_REFLECT_FIELDS(CompileArenaObservation)
}  // namespace mmltk::backend::data::detail
