#include "backend/ml/torch/tests/catch_support.h"
#include "model_state.h"
#include "model.h"
// RF-DETR core integration coverage.
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>
#include "entrypoints/cli/tests/support/cli_path.h"
#include "test_support/process/subprocess_test_utils.hpp"
// Import-bearing support follows every textual standard-library and POSIX test helper.
#include "asset_cache_support.h"
#include "checkpoint_fixture_support/checkpoint_fixture_support.h"
#include "checkpoint_fixture_support/upstream_oracle_fixture.h"
#include "test_support/filesystem_test_utils.hpp"
#include "common/io/file_digest.h"
#include "checkpoint_fixture_support/parity_fixture_support.h"
import mmltk.backend.models.rfdetr.model_export;

namespace mmltk::backend::models::rfdetr::testsupport {
bool validate_onnx_model(const std::filesystem::path& path) {
  try {
    const auto info = load_onnx_model_info(path);
    // Current exports carry checked deployment provenance. A legacy metadata-only
    // graph must be regenerated before it can satisfy the engine fixture.
    return info.deployment && info.class_layout &&
           ResolvedClassLayout(*info.class_layout).semantic() &&
           ResolvedClassLayout(*info.class_layout).output_width() ==
               static_cast<std::size_t>(info.num_classes);
  } catch (const std::exception&) {
    return false;
  }
}
}  // namespace mmltk::backend::models::rfdetr::testsupport
namespace fs = std::filesystem;

namespace {
using mmltk::backend::models::rfdetr::testsupport::kParityFixtureHiddenDim;
using mmltk::backend::models::rfdetr::testsupport::kParityFixtureNumClasses;
using mmltk::backend::models::rfdetr::testsupport::log_fixture_phase;
using mmltk::backend::models::rfdetr::testsupport::parity_fixture_cases;
using mmltk::backend::models::rfdetr::testsupport::ParityFixtureCase;
using mmltk::backend::models::rfdetr::testsupport::write_minimal_upstream_checkpoint;

fs::path mmltk_cli_path() {
  const fs::path cli_path = mmltk::testsupport::mmltk_cli_path();
  if (!fs::exists(cli_path)) {
    throw std::runtime_error("configured mmltk path does not exist: " + cli_path.string());
  }
  return cli_path;
}

std::string command_string(const std::vector<std::string>& args) {
  std::string command;
  for (size_t index = 0; index < args.size(); ++index) {
    if (index > 0) {
      command.push_back(' ');
    }
    command += args[index];
  }
  return command;
}

void run_subprocess(const std::vector<std::string>& args) {
  const auto result = mmltk::testsupport::run_subprocess_capture_output(args);
  INFO("command: " << command_string(args) << "\nexit status: " << result.exit_code << "\n"
                   << result.output_text);
  REQUIRE(result.exit_code == 0);
}

mmltk::backend::models::rfdetr::DecodedNativeModelState normalize_checkpoint(
    const fs::path& input, const fs::path& output) {
  run_subprocess({mmltk_cli_path().string(), "rfdetr", "normalize-weights", "--input",
                  input.string(), "--output", output.string()});
  return mmltk::backend::models::rfdetr::decode_model_state(output);
}

void assert_native_checkpoint(const fs::path& path, const char* expected_preset) {
  const bool path_exists = fs::exists(path);
  REQUIRE(path_exists);
  REQUIRE(mmltk::backend::models::rfdetr::is_native_checkpoint_file(path));
  const auto checkpoint = mmltk::backend::models::rfdetr::decode_model_state(path);
  REQUIRE(checkpoint.metadata.preset_name == expected_preset);
  REQUIRE(checkpoint.metadata.source_kind == "upstream-python");
  REQUIRE(checkpoint.metadata.num_classes == kParityFixtureNumClasses);
  REQUIRE(checkpoint.metadata.num_queries > 0);
  REQUIRE(checkpoint.metadata.num_select > 0);
  const auto& entries = checkpoint.entries();
  REQUIRE(!entries.empty());
  bool found_query_feat = false;
  bool found_class_embed = false;
  for (const auto& entry : entries) {
    if (entry.name == "query_feat.weight") {
      found_query_feat = true;
    }
    if (entry.name == "class_embed.weight") {
      found_class_embed = true;
      REQUIRE(entry.tensor.size(0) == kParityFixtureNumClasses);
      REQUIRE(entry.tensor.size(1) == kParityFixtureHiddenDim);
    }
  }
  REQUIRE(found_query_feat);
  REQUIRE(found_class_embed);
}

TEST_CASE("test_native_rfdetr_cli_checkpoint_smoke",
          "[model][rfdetr][native_integration][cli][integration]") {
  const mmltk::testsupport::ScopedTempDir temp_dir("mmltk_rfdetr_native_integration");
  const fs::path& root = temp_dir.path();
  const fs::path cli_path = mmltk_cli_path();
  const auto& fixtures = parity_fixture_cases();
  for (size_t index = 0; index < fixtures.size(); ++index) {
    const auto& fixture = fixtures[index];
    log_fixture_phase("test_rfdetr_native_integration", index + 1, fixtures.size(), "normalize",
                      fixture.preset_name);
    const auto [upstream_path, native_path] = fixture.weight_paths(root);
    write_minimal_upstream_checkpoint(upstream_path, fixture);
    run_subprocess({
      cli_path.string(),
      "rfdetr",
      "normalize-weights",
      "--input",
      upstream_path.string(),
      "--output",
      native_path.string(),
    });
    assert_native_checkpoint(native_path, fixture.preset_name);
    namespace rf = mmltk::backend::models::rfdetr;
    const auto admitted =
        rf::resolve_model_state(native_path, fixture.preset_name, fixture.input_size);
    rf::NativeRfDetrModel model(admitted.artifacts.config);
    try {
      static_cast<void>(model.stage_normalized_state(
          admitted.model_state.entries(), rf::detail::NormalizedModelStateAdmission::RequiredCore));
      FAIL("the four-tensor storage fixture cannot be admitted as a complete model");
    } catch (const rf::ModelStateAdmissionError& error) {
      CHECK(error.summary().loaded_names.size() == 4);
      CHECK_FALSE(error.summary().missing_names.empty());
    }
  }
}

TEST_CASE("test_native_rfdetr_cached_nano_export_pipeline",
          "[model][rfdetr][native_integration][cli][integration]") {
  const fs::path cli_path = mmltk_cli_path();
  const auto assets =
      mmltk::backend::models::rfdetr::testsupport::ensure_cached_model_assets("rf-detr-nano");
  REQUIRE(fs::exists(assets.upstream_weights_path));
  REQUIRE(fs::exists(assets.native_checkpoint_path));
  REQUIRE(fs::exists(assets.onnx_path));
  REQUIRE(fs::exists(assets.tensorrt_path));
  assert_native_checkpoint(assets.native_checkpoint_path, "rf-detr-nano");
  REQUIRE(assets.onnx_metadata_validated);
  run_subprocess({
    cli_path.string(),
    "rfdetr",
    "info",
    "--tensorrt",
    assets.tensorrt_path.string(),
  });
}
}  // namespace

TEST_CASE("Python artifacts preserve explicit layouts and keep ambiguous names raw after renaming",
          "[model][rfdetr][layout][python]") {
  namespace r = mmltk::backend::models::rfdetr;
  namespace c = mmltk::backend::data::catalog;
  const mmltk::testsupport::ScopedTempDir directory("rfdetr-class-layout-python");
  const auto& fixture = r::testsupport::parity_fixture_cases().front();
  auto source = r::testsupport::make_native_parity_fixture(fixture);
  source.metadata.class_layout =
      r::coco_class_layout({r::ClassLayoutOrigin::Embedded, "explicit test producer", {}});
  const auto path = directory / "custom.pth";
  r::write_upstream_model_state(path, source);
  const auto renamed = directory / "unrelated-name.pth";
  fs::rename(path, renamed);
  const auto admitted = r::decode_model_state(renamed);
  CHECK(admitted.metadata.class_layout == source.metadata.class_layout);
  const r::ResolvedClassLayout semantic(admitted.metadata.class_layout);
  CHECK(semantic.catalog()->names()[79] == "toothbrush");
  CHECK(semantic.physical_references().back() == 79);
  auto synthetic_entries = source.consume_entries();
  synthetic_entries.push_back({"training_supervision.retained_fixture", torch::ones({1})});
  r::testsupport::set_synthetic_model_state(source, std::move(synthetic_entries));
  source.metadata.class_layout =
      r::unresolved_class_layout(r::testsupport::kParityFixtureNumClasses);
  source.metadata.class_layout.class_name_evidence.names = {{"background"}, {"person"}, {"person"}};
  const auto ambiguous = directory / "rf-detr-nano.pth";
  r::write_upstream_model_state(ambiguous, source);
  const auto raw = r::decode_model_state(ambiguous);
  CHECK(raw.metadata.class_layout.class_name_evidence ==
        source.metadata.class_layout.class_name_evidence);
  CHECK(r::ResolvedClassLayout(raw.metadata.class_layout).domain() ==
        c::ClassReferenceDomain::RawOutputSlot);
  CHECK(r::ResolvedClassLayout(raw.metadata.class_layout).catalog()->empty());
  const auto descriptor_path = directory / "binding.classes.json";
  const auto binding =
      r::coco_class_layout({r::ClassLayoutOrigin::DigestDescriptor, "selected descriptor", {}});
  {
    std::ofstream output(descriptor_path);
    output << r::encode_class_descriptor(
        {1U, mmltk::common::io::sha256_hex(mmltk::common::io::sha256_file(ambiguous)), binding});
  }
  const auto normalized = directory / "normalized.pt";
  run_subprocess({mmltk_cli_path().string(), "rfdetr", "normalize-weights", "--input",
                  ambiguous.string(), "--output", normalized.string(), "--class-layout",
                  descriptor_path.string()});
  const auto native = r::decode_model_state(normalized);
  CHECK(r::ResolvedClassLayout(native.metadata.class_layout).domain() ==
        c::ClassReferenceDomain::Foreground);
  CHECK(native.metadata.class_layout.foreground == binding.foreground);
  CHECK(native.metadata.class_layout.class_name_evidence ==
        source.metadata.class_layout.class_name_evidence);
  CHECK(native.tensor_count() == raw.tensor_count());
}

TEST_CASE("All official asset digests admit their exact native topology independently of filename",
          "[model][rfdetr][checkpoint][official][integration][upstream_oracle]") {
  namespace r = mmltk::backend::models::rfdetr;
  namespace fixture = r::testsupport;
  const fixture::UpstreamOracle oracle(fixture::UpstreamOracle::requested());
  mmltk::testsupport::ScopedTempDir directory("rfdetr-official-admission");
  for (const auto& preset : r::kPresetCatalog) {
    CAPTURE(preset.preset_name);
    const auto& asset = fixture::require_weight_asset(preset.canonical_weight_filename);
    const auto original = oracle.official_checkpoint(preset.preset_name);
    const auto renamed = directory / "opaque.pth";
    fixture::remove_if_exists(renamed);
    fs::create_symlink(fs::absolute(original), renamed);
    const auto admitted = r::resolve_model_state(renamed, {}, 0);
    CHECK(admitted.artifacts.config.preset_name == preset.preset_name);
    CHECK(admitted.artifacts.config.num_classes == asset.classifier_width);
    REQUIRE(r::ResolvedClassLayout(admitted.artifacts.class_layout).semantic());
    r::NativeRfDetrModel model(admitted.artifacts.config, admitted.artifacts.class_layout);
    auto candidate = model.stage_normalized_state(
        admitted.model_state.entries(), r::detail::NormalizedModelStateAdmission::RequiredCore);
    REQUIRE(candidate.summary.missing_names.empty());
    REQUIRE(candidate.summary.unexpected_names.empty());
    REQUIRE(candidate.summary.incompatible_names.empty());
    model.commit_normalized_state(std::move(candidate));
    if (preset.task == r::ModelTask::Keypoints) {
      CHECK(admitted.artifacts.config.keypoints_per_class == std::vector<std::uint16_t>{0, 17});
      CHECK(model.class_layout()->physical_references()[0] == -1);
      CHECK(model.class_layout()->physical_references()[1] == 0);
      constexpr std::string_view legacy_prefix = "keypoint_head.keypoint_proj.";
      CHECK(std::ranges::none_of(admitted.model_state.entries(), [&](const auto& entry) {
        return entry.name.starts_with(legacy_prefix);
      }));
      const auto normalized = directory / "keypoint-native.pt";
      const auto restored = normalize_checkpoint(renamed, normalized);
      CHECK(restored.tensor_count() == admitted.model_state.tensor_count());
      CHECK(model.load_normalized_state(restored.entries(), true, &restored.metadata.class_layout)
                .unexpected_names.empty());
      const auto healthy_digest = mmltk::common::io::sha256_file(normalized);
      for (int malformed = 0; malformed < 4; ++malformed) {
        CAPTURE(malformed);
        auto entries = admitted.model_state.entries();
        const auto start = entries.size();
        entries.push_back(
            {"keypoint_head.keypoint_proj.0.weight", torch::zeros({256, 256}, torch::kFloat32)});
        entries.push_back(
            {"keypoint_head.keypoint_proj.0.bias", torch::zeros({256}, torch::kFloat32)});
        entries.push_back(
            {"keypoint_head.keypoint_proj.2.weight", torch::zeros({238, 256}, torch::kFloat32)});
        entries.push_back(
            {"keypoint_head.keypoint_proj.2.bias", torch::zeros({238}, torch::kFloat32)});
        if (malformed == 0)
          entries.pop_back();
        if (malformed == 1)
          entries.back().tensor = torch::zeros({237}, torch::kFloat32);
        if (malformed == 2)
          entries[start].tensor = entries[start].tensor.to(torch::kFloat64);
        if (malformed == 3)
          entries.push_back(
              {"keypoint_head.keypoint_proj.1.bias", torch::zeros({256}, torch::kFloat32)});
        r::DecodedNativeModelState legacy(std::move(entries));
        legacy.metadata = admitted.model_state.metadata;
        legacy.metadata.class_layout.provenance = {
          r::ClassLayoutOrigin::Embedded, "legacy-keypoint-projection", {}};
        const auto external = directory / "malformed-keypoint.pth";
        r::write_upstream_model_state(external, legacy);
        const auto rejected = mmltk::testsupport::run_subprocess_capture_output(
            {mmltk_cli_path().string(), "rfdetr", "normalize-weights", "--input", external.string(),
             "--output", normalized.string()});
        CHECK(rejected.exit_code != 0);
        CHECK(rejected.output_text.find("legacy GroupPose projection") != std::string::npos);
        CHECK(mmltk::common::io::sha256_file(normalized) == healthy_digest);
      }
    }
    if (!preset.decoder_layer_count) {
      auto malformed = admitted.model_state.entries();
      const auto before = model.named_parameters()["class_embed.weight"].clone();
      auto dormant = std::ranges::find(malformed, std::string_view("class_embed.weight"),
                                       &r::NormalizedModelStateEntry::name);
      REQUIRE(dormant != malformed.end());
      dormant->tensor = dormant->tensor.to(torch::kInt64);
      CHECK_THROWS(model.stage_normalized_state(
          malformed, r::detail::NormalizedModelStateAdmission::RequiredCore));
      CHECK(torch::equal(model.named_parameters()["class_embed.weight"], before));
      const auto normalized = directory / "atto-native.pt";
      const auto restored = normalize_checkpoint(renamed, normalized);
      REQUIRE(restored.tensor_count() == admitted.model_state.tensor_count());
      for (std::size_t index = 0; index < restored.tensor_count(); ++index) {
        CHECK(restored.entries()[index].name == admitted.model_state.entries()[index].name);
        CHECK(torch::equal(restored.entries()[index].tensor,
                           admitted.model_state.entries()[index].tensor));
      }
    }
  }
}
