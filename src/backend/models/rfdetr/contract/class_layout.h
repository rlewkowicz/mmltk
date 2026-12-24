#pragma once
#include "src/frameworks/reflection/reflected_declarations.h"
#include "deployment.h"
#include <compare>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>
#include "src/backend/data/catalog/class_catalog.h"
#include "src/backend/models/rfdetr/contract/output_roles.h"
#include "src/backend/models/rfdetr/contract/model_topology.h"
#include "mmltk/frameworks/reflection/materializer.h"
namespace mmltk::backend::models::rfdetr {
inline constexpr std::uint32_t kClassLayoutVersion = 1U;
inline constexpr std::size_t kMaximumClassOutputSlots = 4096U;
inline constexpr std::size_t kClassLayoutByteBudget = 1024U * 1024U;
[[nodiscard]] inline std::filesystem::path class_companion_path(const std::filesystem::path& artifact) {
 auto companion = artifact;
 companion += ".classes.json";
 return companion;
}
enum class ClassSlotRole : std::uint8_t { Foreground, Background, Unused, Unresolved };
enum class ClassScoreEncoding : std::uint8_t { SigmoidLogits, SoftmaxLogits };
enum class NoObjectEncoding : std::uint8_t { AllNegative, ExplicitBackground, Unspecified };
enum class ClassLayoutOrigin : std::uint8_t { Unresolved, NativeTraining, Embedded, DigestDescriptor, VerifiedAsset };
MMLTK_REFLECT_ENUM(ClassSlotRole)
MMLTK_REFLECT_ENUM(ClassScoreEncoding)
MMLTK_REFLECT_ENUM(NoObjectEncoding)
MMLTK_REFLECT_ENUM(ClassLayoutOrigin)
struct ModelClassSlot final {
 ClassSlotRole role = ClassSlotRole::Unresolved;
 std::optional<std::uint32_t> foreground_index;
 auto operator<=>(const ModelClassSlot&) const = default;
};
MMLTK_REFLECT_FIELDS(ModelClassSlot)
struct ClassLayoutProvenance final {
 ClassLayoutOrigin origin = ClassLayoutOrigin::Unresolved;
 MMLTK_MAX_BYTES(1024U) std::string producer;
 MMLTK_MAX_BYTES(64U) std::string artifact_sha256;
 auto operator<=>(const ClassLayoutProvenance&) const = default;
};
MMLTK_REFLECT_FIELDS(ClassLayoutProvenance)
struct ModelClassLayout final {
 std::uint32_t version = kClassLayoutVersion;
 mmltk::backend::data::catalog::OrderedClassCatalog foreground;
 // Producer names without a slot schema are evidence only, never labels.
 mmltk::backend::data::catalog::OrderedClassCatalog class_name_evidence;
 MMLTK_MAX_ITEMS(kMaximumClassOutputSlots) std::vector<ModelClassSlot> slots;
 ClassScoreEncoding scores = ClassScoreEncoding::SigmoidLogits;
 NoObjectEncoding no_object = NoObjectEncoding::Unspecified;
 ClassLayoutProvenance provenance;
 // Only supported producer metadata establishes the independent supervision
 // class axis. A sparse classifier map does not establish that ordering.
 bool supervision_in_foreground_order = false;
 auto operator<=>(const ModelClassLayout&) const = default;
};
MMLTK_REFLECT_FIELDS(ModelClassLayout)
struct ModelClassLayoutSummary final {
 mmltk::backend::data::catalog::ClassReferenceDomain domain = mmltk::backend::data::catalog::ClassReferenceDomain::RawOutputSlot;
 std::uint32_t foreground_count = 0, output_count = 0, background_count = 0, unused_count = 0;
 ClassScoreEncoding scores = ClassScoreEncoding::SigmoidLogits;
 NoObjectEncoding no_object = NoObjectEncoding::Unspecified;
 ClassLayoutProvenance provenance;
 auto operator<=>(const ModelClassLayoutSummary&) const = default;
};
MMLTK_REFLECT_FIELDS(ModelClassLayoutSummary)
// Explicit packet semantics accompany every new artifact. Missing metadata is
// admitted only for the historical named detection/segmentation outputs.
struct RfdetrOutputContract final {
 std::uint32_t version = 1U;
 ModelTask task = ModelTask::Detection;
 MMLTK_MAX_ITEMS(kMaximumClassOutputSlots) std::vector<std::uint16_t> keypoints_per_class;
 auto operator<=>(const RfdetrOutputContract&) const = default;
};
MMLTK_REFLECT_FIELDS(RfdetrOutputContract)
struct ModelClassDescriptor final {
 std::uint32_t version = 1U;
 MMLTK_MAX_BYTES(64U) std::string artifact_sha256;
 ModelClassLayout layout;
 MMLTK_MAX_ITEMS(kMaximumNamedOutputRoles) std::vector<RfdetrNamedOutputRole> output_roles {};
 std::optional<RfdetrOutputContract> output_contract{};
 std::optional<DeploymentArtifactFact> deployment{};
 bool operator==(const ModelClassDescriptor&) const = default;
};
MMLTK_REFLECT_FIELDS(ModelClassDescriptor)
}  // namespace mmltk::backend::models::rfdetr
