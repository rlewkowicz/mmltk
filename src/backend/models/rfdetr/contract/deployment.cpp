#include "deployment.h"
#include "common/io/file_digest.h"
#include "frameworks/reflection/reflected_field_policy.h"
#include "frameworks/reflection/reflection_metadata.h"
#include <format>
#include <stdexcept>

namespace mmltk::backend::models::rfdetr {
static_assert(frameworks::reflection::ingress_policies_are_valid<DeploymentBuild>());

void DeploymentBuild::validate() const {
  if (const auto error = frameworks::reflection::validate_reflected_fields(*this)) {
    throw std::invalid_argument(std::format("invalid RF-DETR deployment field {} ({})",
                                            error->field,
                                            frameworks::reflection::enum_name(error->violation)));
  }
  if (maximum_batch_size &&
      (maximum_batch_size < batch_size || precision == DeploymentPrecision::MixedInt8Float16))
    throw std::invalid_argument(
        "dynamic batch requires a floating graph and maximum batch >= optimum");
  if (!calibration) {
    if (precision == DeploymentPrecision::MixedInt8Float16)
      throw std::invalid_argument("mixed INT8 deployment requires calibration data");
    return;
  }
  if (precision != DeploymentPrecision::MixedInt8Float16)
    throw std::invalid_argument("floating deployment does not use calibration data");
  if ((calibration->source == CalibrationSource::TrainingSplit) != calibration->path.empty())
    throw std::invalid_argument(
        "select either the admitted training split or an explicit calibration path");
}

void DeploymentArtifactFact::validate() const {
  const bool calibrated = precision == DeploymentPrecision::MixedInt8Float16;
  if (precision > DeploymentPrecision::MixedInt8Float16 || version != 1 ||
      recipe != kDeploymentRecipe || calibrated != (calibration_rows > 0) ||
      calibrated != !calibration_sha256.empty() || calibrated != !preprocessing.empty())
    throw std::invalid_argument("invalid RF-DETR deployment provenance");
  if (!source_sha256.empty())
    static_cast<void>(common::io::parse_sha256_hex(source_sha256));
  if (calibrated)
    static_cast<void>(common::io::parse_sha256_hex(calibration_sha256));
}
}  // namespace mmltk::backend::models::rfdetr
