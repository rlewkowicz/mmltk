#pragma once
#include "backend/data/loading/data_loading_options.h"
#include "frameworks/reflection/reflected_declarations.h"
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace mmltk::backend::models::rfdetr {
/// Requested transformation of the deployment graph, independent of native compute policy.
enum class DeploymentPrecision : std::uint8_t {
  /// Retain the floating-point baseline for comparison.
  Float32,
  /// Convert eligible weights and operations to half precision while preserving external I/O types.
  Float16,
  /// Use calibrated explicit quantization on selected paths and floating operations elsewhere.
  MixedInt8Float16
};
MMLTK_REFLECT_ENUM(DeploymentPrecision)

/// Determines row order, normalization and identity evidence for calibration replay.
enum class CalibrationSource : std::uint8_t {
  /// Use regular JPEG, PNG, BMP or WebP images directly under one directory, in path order.
  ImageDirectory,
  /// Read every finite, pre-normalized NCHW row from a compatible floating-point NumPy array.
  NormalizedArray,
  /// Read eligible compiled RGB slots in stored order at the model's exact canvas dimensions.
  CompiledDataset,
  /// Reuse the split already admitted for training without opening a separate calibration path.
  TrainingSplit
};
MMLTK_REFLECT_ENUM(CalibrationSource)

/// One replayable calibration input for mixed-precision deployment.
struct DeploymentCalibration final {
  /// Select exactly one interpretation of the input rows.
  CalibrationSource source = CalibrationSource::ImageDirectory;
  /// Required for external inputs and empty only when reusing the admitted training split.
  MMLTK_MAX_PATH_BYTES std::filesystem::path path;
  /// Positive cap on directory images or eligible compiled slots. Arrays supply every row.
  MMLTK_MINIMUM(int, 1) int image_limit = 100;
  /// Requested transfer route for compiled calibration data.
  mmltk::backend::data::SourceTransfer source_transfer = mmltk::backend::data::SourceTransfer::Auto;
  /// Compare source, path, row limit and transfer setting without reading the calibration data.
  bool operator==(const DeploymentCalibration&) const = default;
};
MMLTK_REFLECT_FIELDS(DeploymentCalibration)

/// Graph preparation choices shared by explicit export, inference and selected-model deployment.
struct DeploymentBuild final {
  /// Conversion applied to the FP32 baseline before publication or engine building.
  DeploymentPrecision precision = DeploymentPrecision::Float16;
  /// Fixed graph batch or preferred batch within a dynamic engine profile.
  MMLTK_MINIMUM(int, 1) int batch_size = 1;
  /// Required only for mixed INT8 and FP16. Floating graphs reject calibration.
  std::optional<DeploymentCalibration> calibration{};
  /// Zero fixes the batch. A positive ceiling selects a floating profile with minimum one
  /// and must accommodate the preferred batch.
  MMLTK_MINIMUM(int, 0) int maximum_batch_size = 0;
  /// Compare precision, both batch bounds and the optional calibration request.
  bool operator==(const DeploymentBuild&) const = default;

  /// Reject invalid reflected bounds, batch profiles and inconsistent calibration choices.
  void validate() const;
};
MMLTK_REFLECT_FIELDS(DeploymentBuild)

/// An optional build for workflows that can proceed without graph preparation.
struct OptionalDeploymentRequest {
  /// An absent build uses supplied inference artifacts or leaves post-training deployment disabled.
  std::optional<DeploymentBuild> deployment{};
  /// Require the same build presence and, when present, equal preparation choices.
  bool operator==(const OptionalDeploymentRequest&) const = default;

  /// Return the explicit graph precision, leaving the choice empty when no build was requested.
  [[nodiscard]] std::optional<DeploymentPrecision> requested_deployment_precision() const noexcept {
    return deployment ? std::optional{deployment->precision} : std::nullopt;
  }
};
MMLTK_REFLECT_FIELDS(OptionalDeploymentRequest)

/// Identity of the conversion recipe accepted in deployment provenance records.
inline constexpr std::string_view kDeploymentRecipe = "rf-detr-trt-b8d29dd-v1";

/// Graph provenance recorded in ONNX metadata or the digest-bound engine companion.
/// A floating input binding alone cannot establish this record.
struct DeploymentArtifactFact final {
  /// Version of the deployment record, independent of the class descriptor schema.
  std::uint32_t version = 1;
  /// Verified precision of the prepared graph, separate from runtime arithmetic.
  DeploymentPrecision precision = DeploymentPrecision::Float32;
  /// Recipe identifier checked against the supported conversion policy.
  MMLTK_MAX_NAME_BYTES std::string recipe{};
  /// SHA-256 of the selected calibration evidence, required for mixed graphs.
  MMLTK_MAX_BYTES(64U) std::string calibration_sha256 {};
  /// Normalization and input conventions used to interpret the calibration rows.
  MMLTK_MAX_NAME_BYTES std::string preprocessing{};
  /// Real sample count excluding copies used to pad the last fixed batch.
  std::uint64_t calibration_rows = 0;
  /// Optional digest of the source artifact before graph preparation.
  MMLTK_MAX_BYTES(64U) std::string source_sha256 {};
  /// Compare all recorded provenance fields, including digests and the real sample count.
  bool operator==(const DeploymentArtifactFact&) const = default;

  /// Reject unsupported recipes, invalid digests and inconsistent calibrated or floating evidence.
  void validate() const;
};
MMLTK_REFLECT_FIELDS(DeploymentArtifactFact)
}  // namespace mmltk::backend::models::rfdetr
