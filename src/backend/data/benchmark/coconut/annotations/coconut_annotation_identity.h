#pragma once  // backend.data private implementation boundary
#include "coconut/detail/coconut_catalog.h"
#include <cstdint>
#include <string>
#include <string_view>

namespace mmltk::backend::data::benchmark_internal {
struct CoconutPhysicalImage;
/// Versions original-mask recovery in input identities and inventory proofs.
inline constexpr std::uint32_t kCoconutRecoveryPolicy = 1;
/// Hashes annotation lineage, physical ID and recovery inputs, sharing the training namespace with
/// unlabeled COCO for label reuse.
[[nodiscard]] std::string coconut_image_input_identity(std::string_view annotations,
                                                       const CoconutPhysicalImage&,
                                                       std::string_view originals);

/// Binds one edition and physical namespace to the dependencies of its normalized annotations.
struct CoconutComponentMetadata {
  /// Identifies the release component whose annotations are being normalized.
  CoconutEdition edition = CoconutEdition::Base;
  /// Selects the namespace in which physical image IDs are interpreted.
  CoconutImageNamespace source = CoconutImageNamespace::CocoTrain;
  /// Seals annotation lineage, physical dependencies and original-mask inputs for cache admission.
  std::string input_identity;
  /// Identifies the recovery rules in effect or stays zero when no originals participate.
  std::uint32_t recovery_policy = 0;
  /// Records the source annotation digest used to restore missing masks.
  std::string original_annotation_identity;
  /// Tracks compile-local annotation lineage incorporated with physical dependencies into the
  /// persisted input identity.
  std::string annotation_input_identity{};
  /// Records the admitted original snapshot generation for detecting withdrawal during assembly.
  std::uint64_t original_generation = 0;
};

/// Maps both Objects365 namespaces to the version-two index vocabulary and COCO namespaces to COCO
/// 2017.
[[nodiscard]] BenchmarkDatasetSource coconut_index_source(CoconutImageNamespace);
/// Builds a normalized partition name from the numeric release and physical namespace identifiers.
[[nodiscard]] std::string coconut_component_split(CoconutEdition, CoconutImageNamespace);
}  // namespace mmltk::backend::data::benchmark_internal
