#pragma once
#include "src/frameworks/reflection/reflected_declarations.h"
#include <cstdint>
#include <filesystem>
#include <optional>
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
 bool operator==(const DeploymentCalibration&) const = default;
};
MMLTK_REFLECT_FIELDS(DeploymentCalibration)
// Explicit exports require a build. Inference and selected-model training deployment
// carry an optional build, defaulting respectively to as-supplied and disabled.
struct DeploymentBuild final {
 DeploymentPrecision precision = DeploymentPrecision::Float16;
 MMLTK_MINIMUM(int, 1) int batch_size = 1;
 std::optional<DeploymentCalibration> calibration;
 bool operator==(const DeploymentBuild&) const = default;
 void validate() const;
};
MMLTK_REFLECT_FIELDS(DeploymentBuild)
}  // namespace mmltk::backend::models::rfdetr
