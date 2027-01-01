#pragma once
#include "backend/models/rfdetr/core/class_layout.h"
#include "backend/models/rfdetr/contract/model_config.h"
#include "backend/models/rfdetr/contract/preset_catalog.h"
#include "backend/models/rfdetr/contract/weight_catalog.h"
#include "backend/models/rfdetr/core/class_artifact.h"
#include "backend/models/rfdetr/contract/workflow_requests.h"
#include "common/io/file_digest.h"
#include "test_support/filesystem_test_utils.hpp"
#include <catch2/catch_test_macros.hpp>
#include <filesystem>
#include <cstdint>
#include <optional>
#include <fstream>
#include <string>
#include <string_view>
#include <utility>

namespace mmltk::backend::models::rfdetr::test_support {
template <class Visitor>
void with_configuration_envelope(Visitor&& visitor) {
  auto config = native_config_from_preset(model_presets().front());
  config.preset_name.assign(60000, 'p');
  SECTION("Long custom name") {
  }
  SECTION("Maximum classifier slots") {
    config = native_config_from_preset(
        *find_model_preset_by_weight_filename("rf-detr-keypoint-preview-xlarge.pth"));
    config.preset_name.assign(52000, 'p');
    config.num_classes = kMaximumClassOutputSlots;
    config.keypoints_per_class.resize(kMaximumClassOutputSlots);
  }
  REQUIRE(native_model_config_valid(config));
  std::forward<Visitor>(visitor)(config);
}

void write_prediction_model(const std::filesystem::path&, std::int64_t queries = 2,
                            bool include_masks = true, std::optional<ModelClassLayout> layout = {},
                            std::int64_t batch_size = 1,
                            const std::filesystem::path& external_logits = {});
[[nodiscard]] PredictRequest prediction_image_fixture(
    const std::filesystem::path& directory, std::int64_t batch_size = 1,
    const std::filesystem::path& external_logits = {});

inline std::string write_class_descriptor_fixture(const std::filesystem::path& path,
                                                  const ModelClassDescriptor& descriptor) {
  auto encoded = encode_class_descriptor(descriptor);
  mmltk::testsupport::write_text_file(path, encoded);
  return encoded;
}

inline ModelClassDescriptor checked_class_descriptor_fixture(const std::filesystem::path& artifact,
                                                             const std::filesystem::path& companion,
                                                             const ModelClassLayout& layout) {
  auto descriptor = detail::read_class_descriptor(companion);
  CHECK(descriptor.artifact_sha256 ==
        mmltk::common::io::sha256_hex(mmltk::common::io::sha256_file(artifact)));
  CHECK(descriptor.layout == layout);
  return descriptor;
}

class ClassArtifactFixture final {
public:
  ClassArtifactFixture(std::filesystem::path artifact, std::string_view bytes,
                       const ModelClassLayout& layout)
      : artifact_(std::move(artifact)), companion_(artifact_.string() + ".classes.json") {
    {
      std::ofstream output(artifact_);
      output << bytes;
    }
    artifact_digest_ = mmltk::common::io::sha256_file(artifact_);
    write_class_descriptor_fixture(companion_,
                                   {1, mmltk::common::io::sha256_hex(artifact_digest_), layout});
    companion_digest_ = mmltk::common::io::sha256_file(companion_);
  }

  void CheckPreserved() const {
    CHECK(mmltk::common::io::sha256_file(artifact_) == artifact_digest_);
    CHECK(mmltk::common::io::sha256_file(companion_) == companion_digest_);
    for (const auto& entry : std::filesystem::directory_iterator(artifact_.parent_path()))
      CHECK_FALSE(entry.is_directory());
  }

private:
  std::filesystem::path artifact_;
  std::filesystem::path companion_;
  mmltk::common::io::Sha256Digest artifact_digest_;
  mmltk::common::io::Sha256Digest companion_digest_;
};
}  // namespace mmltk::backend::models::rfdetr::test_support
