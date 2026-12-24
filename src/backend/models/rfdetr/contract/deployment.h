#pragma once
#include "src/backend/data/loading/data_loading_options.h"
#include "src/frameworks/reflection/reflected_declarations.h"
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
namespace mmltk::backend::models::rfdetr {
enum class DeploymentPrecision : std::uint8_t { Float32, Float16, MixedInt8Float16 };
MMLTK_REFLECT_ENUM(DeploymentPrecision)
enum class CalibrationSource : std::uint8_t { ImageDirectory, NormalizedArray, CompiledDataset, TrainingSplit };
MMLTK_REFLECT_ENUM(CalibrationSource)
struct DeploymentCalibration final {
 CalibrationSource source = CalibrationSource::ImageDirectory;
 MMLTK_MAX_PATH_BYTES std::filesystem::path path;
 // Directory and compiled selections are capped. A normalized array supplies every row.
 MMLTK_MINIMUM(int, 1) int image_limit = 100;
 mmltk::backend::data::SourceTransfer source_transfer = mmltk::backend::data::SourceTransfer::Auto;
 bool operator==(const DeploymentCalibration&) const = default;
};
MMLTK_REFLECT_FIELDS(DeploymentCalibration)
// Explicit exports require a build. Inference and selected-model training deployment
// carry an optional build, defaulting respectively to as-supplied and disabled.
struct DeploymentBuild final {
 DeploymentPrecision precision = DeploymentPrecision::Float16;
 MMLTK_MINIMUM(int, 1) int batch_size = 1;
 std::optional<DeploymentCalibration> calibration{};
 // A positive maximum selects a profile from 1 to this maximum, tuned for batch_size.
 MMLTK_MINIMUM(int, 0) int maximum_batch_size = 0;
 bool operator==(const DeploymentBuild&) const = default;
 void validate() const;
};
MMLTK_REFLECT_FIELDS(DeploymentBuild)
struct OptionalDeploymentRequest {
 std::optional<DeploymentBuild> deployment{};
 bool operator==(const OptionalDeploymentRequest&) const = default;
 [[nodiscard]] std::optional<DeploymentPrecision> requested_deployment_precision() const noexcept { return deployment ? std::optional{deployment->precision} : std::nullopt; }
};
MMLTK_REFLECT_FIELDS(OptionalDeploymentRequest)
inline constexpr std::string_view kDeploymentRecipe = "rf-detr-trt-b8d29dd-v1";
struct DeploymentArtifactFact final {
 std::uint32_t version = 1;
 DeploymentPrecision precision = DeploymentPrecision::Float32;
 MMLTK_MAX_NAME_BYTES std::string recipe{};
 MMLTK_MAX_BYTES(64U) std::string calibration_sha256 {};
 MMLTK_MAX_NAME_BYTES std::string preprocessing{};
 std::uint64_t calibration_rows = 0;
 MMLTK_MAX_BYTES(64U) std::string source_sha256 {};
 bool operator==(const DeploymentArtifactFact&) const = default;
 void validate() const;
};
MMLTK_REFLECT_FIELDS(DeploymentArtifactFact)
}  // namespace mmltk::backend::models::rfdetr
