#pragma once
#include "model_state_fixture.h"
#include "backend/data/compiled/compiled_dataset.h"
#include "backend/data/tests/test_fixture.h"
#include "backend/models/rfdetr/contract/preset_catalog.h"
#include "backend/models/rfdetr/contract/workflow_requests.h"
#include "backend/models/rfdetr/core/class_layout.h"
#include "checkpoint.h"
#include <filesystem>
#include <utility>
#include <torch/utils.h>

namespace mmltk::backend::models::rfdetr::testsupport {
inline auto prepare_training_family(const std::filesystem::path& directory, const char* preset,
                                    int images = 4, int background_images = 0) {
  namespace r = mmltk::backend::models::rfdetr;
  namespace data = mmltk::backend::data;
  auto config = r::native_config_from_preset(*r::find_preset_catalog_entry(preset));
  config.resolution = config.patch_size * config.num_windows * 2;
  config.num_queries = config.num_select = 8;
  config.group_detr = 2;
  data::testsupport::FixtureSpec spec{.root_dir = directory.string(),
                                      .width = config.resolution,
                                      .height = config.resolution,
                                      .num_images = images,
                                      .background_images = background_images};
  data::testsupport::create_compiled_fixture(spec, config.has_keypoints());
  auto source = data::CompiledDataset::open(data::testsupport::compiled_bin_path(spec));
  config.num_classes = static_cast<int>(source.class_catalog()->size()) + 1;
  if (config.has_keypoints())
    config.keypoints_per_class = r::native_training_keypoint_counts(*source.class_catalog());
  const auto seed_path = directory / "seed.pt";
  {
    torch::manual_seed(123);
    r::NativeRfDetrModel model(config, r::native_training_class_layout(*source.class_catalog()));
    r::DecodedNativeModelState seed;
    seed.metadata = r::testsupport::model_checkpoint_metadata(model, "native-fixture", "seed.pt");
    seed.replace_entries(r::testsupport::clone_normalized_model_state(model));
    r::save_native_checkpoint(seed_path, seed);
  }
  TrainRequest request;
  request.preset_name = preset;
  request.weights_path = seed_path;
  request.train_compiled_path = request.val_compiled_path = request.test_compiled_path =
      data::testsupport::compiled_bin_path(spec);
  request.num_queries = config.num_queries;
  request.workers = 4;
  request.compilation_mode = CompilationMode::kNone;
  request.precision = ComputePrecision::Float32;
  request.fused_optimizer = request.progress_bar = false;
  request.freeze_encoder = true;
  request.use_ema = true;
  return std::pair{std::move(config), std::move(request)};
}
}  // namespace mmltk::backend::models::rfdetr::testsupport
