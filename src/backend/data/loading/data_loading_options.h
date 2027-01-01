#pragma once
#include <cstdint>
#include "frameworks/reflection/reflected_declarations.h"
#include "frameworks/reflection/reflection_metadata.h"

namespace mmltk::backend::data {
/// Select host memory and processor locality for native dataset work.
struct NativePlacementOptions {
  /// Request a NUMA node explicitly or leave selection automatic with minus one.
  MMLTK_MINIMUM(int, -1) int numa_node = -1;
  /// Compare the requested NUMA placement.
  bool operator==(const NativePlacementOptions&) const = default;
};
/// Choose the data path used to deliver source bytes to the GPU.
enum class SourceTransfer : std::uint8_t {
  /// Let reader admission select a compatible transfer route.
  Auto,
  /// Fail admission unless direct storage transfer is available.
  DmaRequired,
  /// Stage source bytes on the host and upload them to the device.
  H2d,
  /// Write through a CPU mapping of device memory using GDRCopy.
  GdrCopy
};
MMLTK_REFLECT_ENUM(SourceTransfer)

/// Translate the host-upload preference into one of the two comparison routes.
[[nodiscard]] constexpr SourceTransfer legacy_transfer(bool host_to_device) noexcept {
  return host_to_device ? SourceTransfer::H2d : SourceTransfer::GdrCopy;
}

/// Combine transfer selection, fallback preference and native placement.
struct DataLoadingOptions : NativePlacementOptions {
  /// Specify the source route requested at admission.
  SourceTransfer source_transfer = SourceTransfer::Auto;
  /// Select host upload or GDRCopy for comparison before automatic route admission.
  SourceTransfer legacy_preference = SourceTransfer::H2d;

  /// Require a recognized policy and a comparison preference limited to the two legacy routes.
  [[nodiscard]] constexpr bool valid_source_transfer() const noexcept {
    return (legacy_preference == SourceTransfer::H2d ||
            legacy_preference == SourceTransfer::GdrCopy) &&
           frameworks::reflection::enum_contains(source_transfer);
  }

  /// Resolve automatic selection to its comparison preference before admission and preserve
  /// explicit choices.
  [[nodiscard]] constexpr SourceTransfer comparison() const noexcept {
    return source_transfer == SourceTransfer::Auto ? legacy_preference : source_transfer;
  }

  /// Compare placement, transfer selection and comparison preference.
  bool operator==(const DataLoadingOptions&) const = default;
};

/// Build loading options from a transfer policy and an optional NUMA node.
[[nodiscard]] constexpr DataLoadingOptions data_loading_options(SourceTransfer transfer,
                                                                const int numa_node = -1) noexcept {
  DataLoadingOptions options{};
  options.numa_node = numa_node;
  options.source_transfer = transfer;
  return options;
}
MMLTK_REFLECT_FIELDS(NativePlacementOptions)
MMLTK_REFLECT_FIELDS(DataLoadingOptions)
}  // namespace mmltk::backend::data
