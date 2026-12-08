#include "deployment.h"
#include "src/frameworks/reflection/reflected_field_policy.h"
#include "src/frameworks/reflection/reflection_metadata.h"
#include <format>
#include <stdexcept>
namespace mmltk::backend::models::rfdetr {
static_assert(frameworks::reflection::ingress_policies_are_valid<DeploymentBuild>());
void DeploymentBuild::validate() const {
 if (const auto error = frameworks::reflection::validate_reflected_fields(*this)) {
  throw std::invalid_argument(std::format("invalid RF-DETR deployment field {} ({})", error->field, frameworks::reflection::enum_name(error->violation)));
 }
 if (maximum_batch_size && (maximum_batch_size < batch_size || precision == DeploymentPrecision::MixedInt8Float16))
  throw std::invalid_argument("dynamic batch requires a floating graph and maximum batch >= optimum");
 if (!calibration) {
  if (precision == DeploymentPrecision::MixedInt8Float16) throw std::invalid_argument("mixed INT8 deployment requires calibration data");
  return;
 }
 if (precision != DeploymentPrecision::MixedInt8Float16) throw std::invalid_argument("floating deployment does not use calibration data");
 if ((calibration->source == CalibrationSource::TrainingSplit) != calibration->path.empty())
  throw std::invalid_argument("select either the admitted training split or an explicit calibration path");
}
}  // namespace mmltk::backend::models::rfdetr
