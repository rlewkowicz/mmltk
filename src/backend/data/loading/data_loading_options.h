#pragma once
#include <cstdint>
#include "src/frameworks/reflection/reflected_declarations.h"
#include "src/frameworks/reflection/reflection_metadata.h"
namespace mmltk::backend::data {
struct NativePlacementOptions {
 MMLTK_MINIMUM(int, -1) int numa_node = -1;
 bool operator==(const NativePlacementOptions&) const = default;
};
enum class SourceTransfer : std::uint8_t { Auto, DmaRequired, H2d, GdrCopy };
MMLTK_REFLECT_ENUM(SourceTransfer)
[[nodiscard]] constexpr SourceTransfer legacy_transfer(bool host_to_device) noexcept {
 return host_to_device ? SourceTransfer::H2d : SourceTransfer::GdrCopy;
}
struct DataLoadingOptions : NativePlacementOptions {
 SourceTransfer source_transfer = SourceTransfer::Auto;
 // Migrated preference is only a pre-admission Auto comparison choice.
 SourceTransfer legacy_preference = SourceTransfer::H2d;
 [[nodiscard]] constexpr bool valid_source_transfer() const noexcept {
  return (legacy_preference==SourceTransfer::H2d || legacy_preference==SourceTransfer::GdrCopy) &&
         frameworks::reflection::enum_contains(source_transfer);
 }
 [[nodiscard]] constexpr SourceTransfer comparison() const noexcept {
  return source_transfer==SourceTransfer::Auto ? legacy_preference : source_transfer;
 }
 bool operator==(const DataLoadingOptions&) const = default;
};
[[nodiscard]] constexpr DataLoadingOptions data_loading_options(SourceTransfer transfer, const int numa_node = -1) noexcept {
 DataLoadingOptions options{};
 options.numa_node = numa_node;
 options.source_transfer = transfer;
 return options;
}
MMLTK_REFLECT_FIELDS(NativePlacementOptions)
MMLTK_REFLECT_FIELDS(DataLoadingOptions)
}  // namespace mmltk::backend::data
