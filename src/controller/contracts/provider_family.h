#pragma once
#include <cstddef>
#include <cstdint>
#include "frameworks/reflection/reflection_metadata.h"

namespace mmltk::controller::contracts {
/// Supported accelerator filters in dense, zero-based persisted order.
enum class ProviderGpuFamily : std::uint8_t {
  /// Include marketplace models identified as A100 accelerators.
  A100,
  /// Include offers for the Blackwell B200 family.
  B200,
  /// Include H100 variants in the search.
  H100,
  /// Accept H200 models in the provider inventory.
  H200,
  /// Match supported L4, L20 and L40 model prefixes.
  LSeries
};
MMLTK_REFLECT_ENUM(ProviderGpuFamily)
static_assert(frameworks::reflection::enum_values_match_positions<ProviderGpuFamily>(),
              "provider family order must match dense zero-based persisted positions");
/// Number of distinct accelerator categories available for filtering.
inline constexpr std::size_t kProviderFamilyCapacity =
    frameworks::reflection::enum_entries<ProviderGpuFamily>().size();

/// Check whether the ordinal lies within the reflected family list.
[[nodiscard]] constexpr bool valid_provider_family(ProviderGpuFamily family) noexcept {
  return static_cast<std::size_t>(family) < kProviderFamilyCapacity;
}
}  // namespace mmltk::controller::contracts
