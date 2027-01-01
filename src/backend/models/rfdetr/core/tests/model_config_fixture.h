#pragma once
#include "backend/models/rfdetr/contract/model_config.h"
#include "backend/models/rfdetr/contract/preset_catalog.h"
#include <string_view>
#include <optional>

namespace mmltk::backend::models::rfdetr::test_support {
[[nodiscard]] inline NativeRfDetrConfig small_first_preset_config(
    std::optional<ModelTask> task = {}) {
  auto config = native_config_from_preset(model_presets().front());
  if (task)
    config.task = *task;
  config.resolution = 64;
  config.num_queries = config.num_select = 3;
  return config;
}

[[nodiscard]] inline NativeRfDetrConfig two_layer_config() {
  auto config = small_first_preset_config();
  config.num_classes = 3;
  config.group_detr = 2;
  config.dec_layers = 2;
  config.aux_loss = true;
  return config;
}

[[nodiscard]] inline NativeRfDetrConfig small_preset_config(std::string_view preset) {
  auto config = native_config_from_preset(*find_preset_catalog_entry(preset));
  config.resolution = config.patch_size * config.num_windows * 2;
  config.num_queries = config.num_select = 3;
  return config;
}
}  // namespace mmltk::backend::models::rfdetr::test_support
