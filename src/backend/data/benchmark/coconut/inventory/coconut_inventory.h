#pragma once  // backend.data private implementation boundary
#include "acquisition/detail/benchmark_cache.h"
#include "coconut/detail/coconut_catalog.h"
#include "frameworks/reflection/reflected_field_policy.h"
#include <array>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <vector>

namespace mmltk::backend::data::benchmark_internal {
/// Identifies a canonical JPEG within one physical source generation.
struct CoconutPhysicalImage {
  /// Specifies the namespace defining valid archive names and image IDs.
  CoconutImageNamespace source = CoconutImageNamespace::CocoTrain;
  /// Matches the numeric identity encoded in the member's filename.
  std::uint64_t image_id = 0;
  /// Locates the image's source patch within its namespace.
  std::uint16_t shard = 0;
  /// Stores the canonical archive-relative JPEG path.
  std::string member;
  /// Binds this record to the archive generation used for discovery.
  std::string archive_identity;
  /// Compares source, ID, shard, member spelling and archive identity.
  bool operator==(const CoconutPhysicalImage&) const = default;
};
MMLTK_REFLECT_FIELDS(CoconutPhysicalImage)

/// Joins a physical JPEG to the corresponding offered release annotation.
struct CoconutInventoryImage {
  /// Identifies the admitted physical image and archive generation.
  CoconutPhysicalImage physical;
  /// Preserves the annotation release's image ID independently of the physical ID.
  std::uint64_t release_image_id = 0;
  /// Records the image position in source order before selection.
  std::uint64_t source_ordinal = 0;
  /// Compares both the complete physical identity and release placement.
  bool operator==(const CoconutInventoryImage&) const = default;
};
MMLTK_REFLECT_FIELDS(CoconutInventoryImage)

/// Links a release object to its recovered original or records an unresolved omission.
struct CoconutRecoveredObject {
  /// Identifies the offered panoptic segment in the release.
  std::uint64_t annotation_id = 0;
  /// Locates the object in the annotation source sequence.
  std::uint64_t source_ordinal = 0;
  /// Preserves the source category used to validate recovery.
  std::uint64_t source_category_id = 0;
  /// Identifies the matched original annotation, using zero for an omission.
  std::uint64_t original_annotation_id = 0;
};
MMLTK_REFLECT_FIELDS(CoconutRecoveredObject)

/// Records the recovered and unresolved objects for a single physical image.
struct CoconutRecoveryImage {
  /// Matches the corresponding normalized image header.
  std::uint64_t image_id = 0;
  /// Counts unresolved objects and must equal the omission list length for recovery admission.
  std::uint64_t unresolved = 0;
  /// Lists recovered objects with distinct matched original IDs.
  std::vector<CoconutRecoveredObject> objects{};
  /// Lists omitted release objects with original annotation ID zero.
  std::vector<CoconutRecoveredObject> omissions{};
};
MMLTK_REFLECT_FIELDS(CoconutRecoveryImage)

/// Defines the declaration-ordered little-endian inventory prefix for physical and component
/// records.
struct InventoryHeader {
  /// Identifies the version-one COCONut inventory encoding.
  std::uint64_t magic = 0x314E564954554E43ULL;
  /// Selects the inventory record layout and recovery trailer convention.
  std::uint32_t version = 1;
  /// Binds inventory reuse to the benchmark cache schema.
  std::uint32_t cache_schema = kBenchmarkCacheSchemaVersion;
  /// Identifies the normalization policy that produced the stored rows.
  std::string normalization = std::string(kCoconutNormalizationRevision);
  /// Identifies the source archive or component dependencies authorized by this inventory.
  std::string input_identity;
  /// Identifies the annotation release for component inventories.
  CoconutEdition edition = CoconutEdition::Base;
  /// Specifies the shared physical namespace of all following records.
  CoconutImageNamespace source = CoconutImageNamespace::CocoTrain;
  /// Identifies the source patch for a physical archive inventory.
  std::uint16_t shard = 0;
  /// Selects component rows with release placement instead of physical archive rows alone.
  bool component = false;
  /// Declares the number of records preceding any recovery trailer.
  std::uint64_t count = 0;
};
MMLTK_REFLECT_FIELDS(InventoryHeader)
// CNUTIVN1 is a declaration-order little-endian format, not a native struct dump.
// These fixed expectations guard version 1 and its recovery trailer; they do not drive any codec.
static_assert(CHAR_BIT == 8 && sizeof(bool) == 1 && sizeof(std::uint8_t) == 1 &&
              sizeof(std::uint16_t) == 2 && sizeof(std::uint32_t) == 4 &&
              sizeof(std::uint64_t) == 8);
static_assert(std::is_same_v<std::underlying_type_t<CoconutEdition>, std::uint8_t>);
static_assert(std::is_same_v<std::underlying_type_t<CoconutImageNamespace>, std::uint8_t>);
static_assert([] consteval {
  const auto matches = []<class Record, class... Types>(
                           std::type_identity<std::tuple<Types...>>,
                           const std::array<std::string_view, sizeof...(Types)>& names) consteval {
    constexpr const auto& fields = mmltk::frameworks::reflection::field_declarations<Record>();
    /// Provides compile-time member declarations for checking persisted names, types and order.
    using Fields = std::remove_cvref_t<decltype(fields)>;
    static_assert(fields.size() == sizeof...(Types));
    Fields::Visit([]<class Declaration, std::size_t Index>() {
      static_assert(std::is_same_v<typename Declaration::member_type,
                                   std::tuple_element_t<Index, std::tuple<Types...>>>);
    });
    for (std::size_t index = 0; index < names.size(); ++index) {
      if (fields[index].member_name != names[index])
        return false;
    }
    return true;
  };
  return matches.template operator()<CoconutPhysicalImage>(
             std::type_identity<std::tuple<CoconutImageNamespace, std::uint64_t, std::uint16_t,
                                           std::string, std::string>>{},
             {"source", "image_id", "shard", "member", "archive_identity"}) &&
         matches.template operator()<CoconutInventoryImage>(
             std::type_identity<std::tuple<CoconutPhysicalImage, std::uint64_t, std::uint64_t>>{},
             {"physical", "release_image_id", "source_ordinal"}) &&
         matches.template operator()<CoconutRecoveredObject>(
             std::type_identity<
                 std::tuple<std::uint64_t, std::uint64_t, std::uint64_t, std::uint64_t>>{},
             {"annotation_id", "source_ordinal", "source_category_id", "original_annotation_id"}) &&
         matches.template operator()<CoconutRecoveryImage>(
             std::type_identity<
                 std::tuple<std::uint64_t, std::uint64_t, std::vector<CoconutRecoveredObject>,
                            std::vector<CoconutRecoveredObject>>>{},
             {"image_id", "unresolved", "objects", "omissions"}) &&
         matches.template operator()<InventoryHeader>(
             std::type_identity<std::tuple<std::uint64_t, std::uint32_t, std::uint32_t, std::string,
                                           std::string, CoconutEdition, CoconutImageNamespace,
                                           std::uint16_t, bool, std::uint64_t>>{},
             {"magic", "version", "cache_schema", "normalization", "input_identity", "edition",
              "source", "shard", "component", "count"});
}());
}  // namespace mmltk::backend::data::benchmark_internal
