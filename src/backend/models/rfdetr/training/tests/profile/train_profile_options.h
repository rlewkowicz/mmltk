#pragma once
#include "test_support/profile/profile_runner_common.h"
#include "frameworks/reflection/cli_declarations.h"
#include "frameworks/reflection/reflected_field_policy.h"
#include "backend/models/rfdetr/contract/training_supervision.h"
#include <stdexcept>
#include <string>

namespace mmltk::backend::models::rfdetr::test_support {
inline constexpr int kProfileFixtureImages = 24;

struct TrainProfileOptions final : mmltk::testsupport::CommonProfileOptions {
  TrainProfileOptions() : CommonProfileOptions{.workers = 16} {}

  std::string test_dir = "/tmp/mmltk_rfdetr_train_profile";
  std::string weights_path;
  bool keep_artifacts = false;
  int width = 432;
  int height = 432;
  int num_images = kProfileFixtureImages;
  int epochs = 1;
  int lanes = 0;
  int prefetch_factor = 2;
  int compile_workers = -1;
  int seed = 42;
  std::string assignment = std::string{cli_enum_spelling(TrainAssignmentKind::Hungarian)};
  bool denoising = false;

  void Finalize() const {
    if (weights_path.empty()) {
      throw std::runtime_error("RF-DETR train profile runner requires --weights-path");
    }
    if (width <= 0 || height <= 0 || num_images <= 0 || batch_size <= 0 || epochs <= 0 ||
        device_id < 0 || workers < 0 || lanes < 0 || prefetch_factor <= 0 || repetitions <= 0 ||
        warmup_runs < 0) {
      throw std::runtime_error(
          "numeric options must be positive except lanes and warmup-runs, which may be zero");
    }
    if (num_images < batch_size) {
      throw std::runtime_error("num-images must be at least batch-size for RF-DETR train profile");
    }
    if (num_images != kProfileFixtureImages) {
      throw std::runtime_error(
          "RF-DETR matcher-route profile requires the complete 24-image fixture");
    }
    if (!train_assignment_from_spelling(assignment).has_value()) {
      throw std::runtime_error(
          "assignment must use the canonical spelling 'hungarian' or 'match-free'");
    }
  }
};
MMLTK_REFLECT_FIELDS(TrainProfileOptions)
using TrainProfile = frameworks::reflection::CliScope<TrainProfileOptions>;
inline constexpr auto kTrainProfileOptions =
    mmltk::testsupport::profile_options<TrainProfileOptions>(
        MMLTK_CLI_OPTION(TrainProfile, test_dir, "Synthetic dataset directory"),
        MMLTK_CLI_OPTION(TrainProfile, weights_path, "Training weights"),
        MMLTK_CLI_OPTION(TrainProfile, keep_artifacts, "Retain generated artifacts"),
        MMLTK_CLI_OPTION(TrainProfile, width, "Image width"),
        MMLTK_CLI_OPTION(TrainProfile, height, "Image height"),
        MMLTK_CLI_OPTION(TrainProfile, num_images, "Fixture image count"),
        MMLTK_CLI_OPTION(TrainProfile, epochs, "Training epochs"),
        MMLTK_CLI_OPTION(TrainProfile, lanes, "Training lanes"),
        MMLTK_CLI_OPTION(TrainProfile, prefetch_factor, "Prefetch factor"),
        MMLTK_CLI_OPTION(TrainProfile, compile_workers, "Dataset compiler workers"),
        MMLTK_CLI_OPTION(TrainProfile, seed, "Random seed"),
        MMLTK_CLI_OPTION(TrainProfile, assignment, "Training assignment"),
        MMLTK_CLI_NAMED(TrainProfile, denoising, "--dn", "Enable denoising"));
}  // namespace mmltk::backend::models::rfdetr::test_support
