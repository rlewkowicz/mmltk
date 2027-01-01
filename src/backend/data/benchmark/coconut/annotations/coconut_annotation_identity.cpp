#include "coconut_annotation_identity.h"
#include "coconut/inventory/coconut_inventory.h"
#include "common/io/file_digest.h"
#include "pch_std.h"
#include "pch_json.h"

namespace mmltk::backend::data::benchmark_internal {
std::string coconut_image_input_identity(std::string_view annotations,
                                         const CoconutPhysicalImage& physical,
                                         std::string_view originals) {
  const auto material = nlohmann::json{
    {"domain", "coconut-image-labels-v1"},
    {"annotations", annotations},
    {"physical",
     {physical.source == CoconutImageNamespace::CocoUnlabeled ? CoconutImageNamespace::CocoTrain
                                                              : physical.source,
      physical.image_id}},
    {"recovery_policy", originals.empty() ? 0 : kCoconutRecoveryPolicy},
    {"originals",
     originals}}.dump();
  return mmltk::common::io::sha256_text_hex(material);
}

BenchmarkDatasetSource coconut_index_source(CoconutImageNamespace source) {
  return source == CoconutImageNamespace::Objects365V1 ||
                 source == CoconutImageNamespace::Objects365V2
             ? BenchmarkDatasetSource::kObjects365V2
             : BenchmarkDatasetSource::kCoco2017;
}

std::string coconut_component_split(CoconutEdition edition, CoconutImageNamespace source) {
  return "coconut-" + std::to_string(static_cast<unsigned>(edition)) + "-" +
         std::to_string(static_cast<unsigned>(source));
}
}  // namespace mmltk::backend::data::benchmark_internal
