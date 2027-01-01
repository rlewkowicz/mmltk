#pragma once
#include <filesystem>
#include <cstddef>
#include <catch2/catch_test_macros.hpp>
#include "controller/contracts/settings/gui_settings_mutation.h"
#include "controller/services/settings/settings_store.h"
#include "controller/services/settings/settings_location.h"
#include "controller/services/settings/settings_system.h"
#include <utility>

namespace mmltk::controller::test_support {
struct LoadedSettingsFixture {
  const services::SettingsLocation location;
  SettingsSystem settings;

  explicit LoadedSettingsFixture(services::SettingsLocation input) : location(std::move(input)) {
    REQUIRE(settings.Load(location).applied());
  }
};

[[nodiscard]] inline services::SettingsLocation install_settings(
    const std::filesystem::path& root, const contracts::GuiSettingsState& settings) {
  const services::SettingsLocation location{(root / "settings.json").string()};
  REQUIRE(services::SettingsStore::save(location.value(), settings, 1U).succeeded());
  return location;
}

struct ObservedSettingsFixture {
  std::size_t published = 0;
  SettingsSystem settings{[this](auto) { ++published; }};

  ObservedSettingsFixture(const services::SettingsLocation& location,
                          const contracts::GuiSettingsState& initial) {
    REQUIRE(services::SettingsStore::save(location.value(), initial, 1U).succeeded());
    REQUIRE(settings.Load(location).applied());
  }
};

[[nodiscard]] inline services::SettingsLocation install_settings(
    const std::filesystem::path& root) {
  auto settings = contracts::default_gui_settings_state();
  settings.workflows.train.dataset_source_dir = root / "source";
  settings.workflows.train.compiled_dataset_dir = root / "compiled";
  settings.workflows.train.request.train_compiled_path = root / "train.bin";
  settings.workflows.train.request.val_compiled_path = root / "val.bin";
  settings.workflows.train.request.test_compiled_path.clear();
  settings.workflows.train.request.weights_path = root / "weights.pt";
  settings.workflows.train.output = {.automatic = false, .directory = (root / "training").string()};
  settings.workflows.train.model_source = contracts::ModelSelectionSource::Custom;
  settings.workflows.train.model_input = contracts::ModelArtifactInputKind::Weights;
  settings.workflows.train.remote_container_image = "mmltk-test";
  settings.workflows.train.remote_launch_template = "mmltk-test";
  settings.workflows.validate.request.compiled_path = root / "val.bin";
  settings.workflows.validate.request.weights_path = root / "weights.pt";
  settings.workflows.validate.output = {.automatic = false,
                                        .directory = (root / "validation").string()};
  settings.workflows.validate.model_source = contracts::ModelSelectionSource::Custom;
  settings.workflows.validate.model_input = contracts::ModelArtifactInputKind::Weights;
  settings.workflows.predict.source.compiled_path = (root / "train.bin").string();
  settings.workflows.predict.request.weights_path = root / "weights.pt";
  settings.workflows.predict.output = {.automatic = false,
                                       .directory = (root / "prediction").string()};
  settings.workflows.predict.model_source = contracts::ModelSelectionSource::Custom;
  settings.workflows.predict.model_input = contracts::ModelArtifactInputKind::Weights;
  settings.workflows.export_state.weights_path = root / "weights.pt";
  settings.workflows.export_state.output = {.automatic = false,
                                            .directory = (root / "export").string()};
  // CLEANUP-IGNORE: The model-admission test deliberately specifies its own settings facts independently of the generic persisted-settings fixture.
  settings.workflows.export_state.model_source = contracts::ModelSelectionSource::Custom;
  settings.workflows.export_state.model_input = contracts::ModelArtifactInputKind::Weights;
  REQUIRE(contracts::gui_settings_valid(settings));
  return install_settings(root, settings);
}
}  // namespace mmltk::controller::test_support
