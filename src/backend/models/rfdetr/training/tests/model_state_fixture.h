#pragma once
#include "backend/models/rfdetr/core/model.h"
#include "backend/models/rfdetr/core/model_state.h"
#include <string>
#include "backend/models/rfdetr/core/model_tensors.h"
#include <utility>
#include <vector>

namespace mmltk::backend::models::rfdetr::testsupport {
[[nodiscard]] inline NativeCheckpointMetadata model_checkpoint_metadata(
    const NativeRfDetrModel& model, std::string source_kind, std::string source_path) {
  NativeCheckpointMetadata metadata;
  metadata.capture_required(model.config());
  metadata.class_layout = model.class_layout()->record();
  metadata.native_configuration = encode_checkpoint_configuration(model.config());
  metadata.source_kind = std::move(source_kind);
  metadata.source_path = std::move(source_path);
  return metadata;
}

inline std::vector<NormalizedModelStateEntry> clone_normalized_model_state(
    const NativeRfDetrModel& module, const bool copy_to_cpu = false) {
  return model_tensors(module).collect_detached<NormalizedModelStateEntry>(
      [copy_to_cpu](auto tensor) {
        if (copy_to_cpu)
          tensor = tensor.cpu();
        return tensor.clone();
      });
}
}  // namespace mmltk::backend::models::rfdetr::testsupport
