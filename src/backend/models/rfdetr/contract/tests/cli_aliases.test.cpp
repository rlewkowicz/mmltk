#include <stdexcept>
// RF-DETR command spelling coverage.
#include <algorithm>
#include <array>
#include <string>
#include <string_view>
#include <vector>
#include <catch2/catch_test_macros.hpp>
#include "src/backend/data/loading/data_loading_options.h"
#include "src/entrypoints/cli/tests/support/cli_path.h"
#include "src/entrypoints/cli/rfdetr_cli_options.h"
#include "src/frameworks/reflection/reflected_descriptors.h"
#include "src/test_support/subprocess_test_utils.hpp"
namespace {
using namespace mmltk::testsupport;
SubprocessResult run_train_options(std::initializer_list<const char*> options);
void require_missing_training_input(const SubprocessResult& result) {
 REQUIRE(result.exit_code == 1);
 REQUIRE(result.output_text.find("requires --train-compiled") != std::string::npos);
}
void test_evaluate_aliases_require_compiled() {
 const std::string cli_path = mmltk_cli_path();
 for (const char* alias : {"evaluate", "eval", "val"}) {
  const SubprocessResult result = run_subprocess_capture_output({
   cli_path,
   "rfdetr",
   alias,
  });
  REQUIRE((result.exit_code == 1));
  REQUIRE((result.output_text.find("rfdetr evaluate requires --compiled") != std::string::npos));
 }
}
void test_validate_still_routes_to_validate() {
 const SubprocessResult result = run_subprocess_capture_output({
  mmltk_cli_path(),
  "rfdetr",
  "validate",
 });
 REQUIRE((result.exit_code == 1));
 REQUIRE((result.output_text.find("rfdetr validate requires --compiled") != std::string::npos));
}
void test_validate_help_lists_recompile_compile_options() {
 const SubprocessResult result = run_subprocess_capture_output({
  mmltk_cli_path(),
  "rfdetr",
  "validate",
  "--help",
 });
 REQUIRE((result.exit_code == 0));
 REQUIRE((result.output_text.find("--recompile") != std::string::npos));
 CHECK(result.output_text.find("--resize-mode") != std::string::npos);
 CHECK(result.output_text.find("--candidate-count") != std::string::npos);
 CHECK(result.output_text.find("--lanes") != std::string::npos);
 CHECK(result.output_text.find("--num-queries") == std::string::npos);
 REQUIRE((result.output_text.find("--compile-workers") != std::string::npos));
 REQUIRE((result.output_text.find("--compile-cuda-mask-batch-size") != std::string::npos));
 REQUIRE((result.output_text.find("--compile-cuda-device-id") != std::string::npos));
}
void test_top_level_help_lists_primary_commands() {
 const SubprocessResult result = run_subprocess_capture_output({
  mmltk_cli_path(),
  "--help",
 });
 REQUIRE((result.exit_code == 0));
 REQUIRE((result.output_text.find("compile") != std::string::npos));
 REQUIRE((result.output_text.find("bench") != std::string::npos));
 REQUIRE((result.output_text.find("info") != std::string::npos));
 REQUIRE((result.output_text.find("rfdetr") != std::string::npos));
}
void test_predict_help_lists_model_inputs() {
 const SubprocessResult result = run_subprocess_capture_output({
  mmltk_cli_path(),
  "rfdetr",
  "predict",
  "--help",
 });
 REQUIRE((result.exit_code == 0));
 REQUIRE((result.output_text.find("--compiled") != std::string::npos));
 REQUIRE((result.output_text.find("--output") != std::string::npos));
 REQUIRE((result.output_text.find("--weights") != std::string::npos));
 REQUIRE((result.output_text.find("--onnx") != std::string::npos));
 REQUIRE((result.output_text.find("--tensorrt") != std::string::npos));
}
// CLEANUP-IGNORE -- each CLI scenario keeps its command and expected diagnostic adjacent.
void test_info_requires_exactly_one_model_input() {
 const SubprocessResult result = run_subprocess_capture_output({
  mmltk_cli_path(),
  "rfdetr",
  "info",
 });
 REQUIRE((result.exit_code == 1));
 REQUIRE((result.output_text.find("rfdetr info requires exactly one of --onnx or --tensorrt") != std::string::npos));
}
// CLEANUP-IGNORE -- each CLI scenario keeps its command and expected diagnostic adjacent.
void test_normalize_weights_requires_paths() {
 const SubprocessResult result = run_subprocess_capture_output({
  mmltk_cli_path(),
  "rfdetr",
  "normalize-weights",
 });
 REQUIRE((result.exit_code == 1));
 REQUIRE((result.output_text.find("rfdetr normalize-weights requires --input and --output") != std::string::npos));
}
void test_train_help_lists_training_controls() {
 const SubprocessResult result = run_subprocess_capture_output({
  mmltk_cli_path(),
  "rfdetr",
  "train",
  "--help",
 });
 REQUIRE((result.exit_code == 0));
 REQUIRE((result.output_text.find("--optimizer") != std::string::npos));
 REQUIRE((result.output_text.find("--momentum") != std::string::npos));
 REQUIRE((result.output_text.find("--warmup-momentum") != std::string::npos));
 REQUIRE((result.output_text.find("adamw, muon, or sgd") != std::string::npos));
 REQUIRE((result.output_text.find("fused AdamW backend") != std::string::npos));
 REQUIRE((result.output_text.find("AdamW only") != std::string::npos));
 const auto single = result.output_text.find("--device-id");
 const auto multiple = result.output_text.find("--device-ids");
 REQUIRE((single != std::string::npos));
 REQUIRE((multiple != std::string::npos));
 REQUIRE((single < multiple));
 for (const char* option : {
       "--assignment",
       "--match-free-rho",
       "--match-free-correspondence-weight",
       "--match-free-query-weight",
       "--dn",
       "--no-dn",
       "--dn-groups",
       "--dn-label-noise-ratio",
       "--dn-center-noise-scale",
       "--dn-size-noise-scale",
      }) {
  REQUIRE((result.output_text.find(option) != std::string::npos));
 }
 REQUIRE((result.output_text.find("hungarian or match-free") != std::string::npos));
 std::size_t previous = 0U;
 for (const std::string_view option :
  {"--aug-geometry-prob", "--aug-geometry-min-strength", "--aug-geometry-max-strength", "--aug-resize-prob", "--aug-resize-min-strength", "--aug-resize-max-strength", "--aug-color-prob",
   "--aug-color-min-strength", "--aug-color-max-strength", "--aug-noise-prob", "--aug-noise-min-strength", "--aug-noise-max-strength", "--aug-blur-prob", "--aug-blur-min-strength",
   "--aug-blur-max-strength", "--aug-occlusion-prob", "--aug-occlusion-min-strength", "--aug-occlusion-max-strength"}) {
  const auto position = result.output_text.find(option, previous);
  REQUIRE(position != std::string::npos);
  previous = position + option.size();
 }
}
void test_train_assignment_spellings_parse_through_the_canonical_descriptor() {
 for (const char* assignment : {"hungarian", "match-free"}) {
  const auto result = run_train_options({"--assignment", assignment});
  REQUIRE((result.exit_code == 1));
  REQUIRE((result.output_text.find("requires --train-compiled") != std::string::npos));
 }
 const auto invalid = run_train_options({"--assignment", "MatchFree"});
 REQUIRE((invalid.exit_code == 1));
 REQUIRE((invalid.output_text.find("--assignment") != std::string::npos));
}
void test_train_supervision_values_parse_as_one_nested_configuration() {
 const auto enabled = run_train_options({
  "--assignment",
  "match-free",
  "--match-free-rho",
  "0.99999994",
  "--match-free-correspondence-weight",
  "0.75",
  "--match-free-query-weight",
  "1.25",
  "--dn",
  "--dn-groups",
  "10",
  "--dn-label-noise-ratio",
  "0.3",
  "--dn-center-noise-scale",
  "1e-45",
  "--dn-size-noise-scale",
  "0.99999994",
 });
 require_missing_training_input(enabled);
 const auto disabled = run_train_options({"--assignment", "hungarian", "--no-dn"});
 require_missing_training_input(disabled);
}
SubprocessResult run_train_options(std::initializer_list<const char*> options) {
 std::vector<std::string> arguments{mmltk_cli_path(), "rfdetr", "train"};
 arguments.insert(arguments.end(), options.begin(), options.end());
 return run_subprocess_capture_output(arguments);
}
void test_train_device_grammar_and_conflicts_are_preserved() {
 for (const auto options : {
       std::initializer_list<const char*>{"--device-id", "0"},
       std::initializer_list<const char*>{"--device-ids", "0,2"},
      }) {
  // CLEANUP-IGNORE: The normalized blocks assert different required CLI errors, preserving independent option-validation oracles.
  const auto result = run_train_options(options);
  REQUIRE((result.exit_code == 1));
  REQUIRE((result.output_text.find("requires --train-compiled") != std::string::npos));
 }
 for (const auto options : {
       std::initializer_list<const char*>{"--device-id", "0", "--device-ids", "0,2"},
       std::initializer_list<const char*>{"--device-ids", "0,2", "--device-id", "0"},
      }) {
  // CLEANUP-IGNORE: The normalized blocks assert different required CLI errors, preserving independent option-validation oracles.
  const auto result = run_train_options(options);
  REQUIRE((result.exit_code == 1));
  REQUIRE((result.output_text.find("accepts only one of --device-id/--gpu or --device-ids") != std::string::npos));
 }
 for (const auto value : {"0,,2", "0,0", "-1", "zero", "0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16"}) {
  const auto result = run_train_options({"--device-ids", value});
  REQUIRE((result.exit_code == 1));
  REQUIRE((result.output_text.find("--device-ids") != std::string::npos));
 }
 const auto duplicate = run_train_options({"--device-id", "0", "--device-id", "0"});
 REQUIRE((duplicate.output_text.find("duplicate option") != std::string::npos));
 const auto unknown = run_train_options({"--unknown-train-option"});
 REQUIRE((unknown.output_text.find("unknown option") != std::string::npos));
}
}  // namespace
TEST_CASE("test_evaluate_aliases_require_compiled", "[model][rfdetr][cli_aliases][cli]") { test_evaluate_aliases_require_compiled(); }
TEST_CASE("test_validate_still_routes_to_validate", "[model][rfdetr][cli_aliases][cli]") { test_validate_still_routes_to_validate(); }
TEST_CASE("test_validate_help_lists_recompile_compile_options", "[model][rfdetr][cli_aliases][cli]") { test_validate_help_lists_recompile_compile_options(); }
TEST_CASE("test_top_level_help_lists_primary_commands", "[model][rfdetr][cli_aliases][cli]") { test_top_level_help_lists_primary_commands(); }
TEST_CASE("test_predict_help_lists_model_inputs", "[model][rfdetr][cli_aliases][cli]") { test_predict_help_lists_model_inputs(); }
TEST_CASE("test_info_requires_exactly_one_model_input", "[model][rfdetr][cli_aliases][cli]") { test_info_requires_exactly_one_model_input(); }
TEST_CASE("test_normalize_weights_requires_paths", "[model][rfdetr][cli_aliases][cli]") { test_normalize_weights_requires_paths(); }
TEST_CASE("test_train_help_lists_training_controls", "[model][rfdetr][cli_aliases][cli][training_supervision]") { test_train_help_lists_training_controls(); }
TEST_CASE("test_train_assignment_spellings_parse_through_the_canonical_descriptor", "[model][rfdetr][cli_aliases][cli][training_supervision]") {
 test_train_assignment_spellings_parse_through_the_canonical_descriptor();
}
TEST_CASE("test_train_supervision_values_parse_as_one_nested_configuration", "[model][rfdetr][cli_aliases][cli][training_supervision]") {
 test_train_supervision_values_parse_as_one_nested_configuration();
}
TEST_CASE("test_train_device_grammar_and_conflicts_are_preserved", "[model][rfdetr][cli_aliases][cli]") { test_train_device_grammar_and_conflicts_are_preserved(); }
TEST_CASE("compiled image commands expose opt-in GDRCopy and reject the removed H2D flag", "[cli][transport]") {
 for (const std::string command : {"bench", "train", "evaluate", "validate", "predict"}) {
  std::vector<std::string> arguments{mmltk_cli_path()};
  if (command != "bench") arguments.emplace_back("rfdetr");
  arguments.push_back(command);
  arguments.emplace_back("--help");
  const auto help = run_subprocess_capture_output(arguments);
  REQUIRE(help.exit_code == 0);
  CHECK(help.output_text.find("--source-transfer") != std::string::npos);
  CHECK(help.output_text.find("--gdrcopy") != std::string::npos);
  CHECK(help.output_text.find("--h2d-dataloader") == std::string::npos);
  arguments.back() = "--h2d-dataloader";
  const auto removed = run_subprocess_capture_output(arguments);
  CHECK(removed.exit_code != 0);
  CHECK(removed.output_text.find("unknown option") != std::string::npos);
 }
}
TEST_CASE("prediction CLI rejects an omitted JSON destination before model work", "[cli][prediction]") {
 const auto result = mmltk::testsupport::run_subprocess_capture_output({mmltk_cli_path(), "rfdetr", "predict", "--image", "/not-opened.png", "--weights", "/not-opened.pt"});
 CHECK(result.exit_code == 1);
 CHECK(result.output_text.find("requires --output") != std::string::npos);
}
TEST_CASE("Native prediction and evaluation retain compilation CLI spellings", "[rfdetr][cli][compilation]") {
 for (const char* command : {"predict", "evaluate"}) {
  const auto result = mmltk::testsupport::run_subprocess_capture_output({mmltk::testsupport::mmltk_cli_path(), "rfdetr", command, "--help"});
  REQUIRE(result.exit_code == 0);
  CHECK(result.output_text.find("--compile-mode") != std::string::npos);
 }
}
TEST_CASE("Training JSON is mutually exclusive bounded and shares scalar recipe admission", "[rfdetr][cli][training]") {
 for (const auto options :
  {std::initializer_list<const char*>{"--request-json", "{}", "--epochs", "4"}, std::initializer_list<const char*>{"--optimizer", "sgd", "--request-json", "{}"},
   std::initializer_list<const char*>{"--request-json", "{}", "--precision", "Float32"}, std::initializer_list<const char*>{"--request-json", "{}", "--epochs", "1"},
   std::initializer_list<const char*>{"--request-json", "{}", "--nesterov=false"}}) {
  const auto result = run_train_options(options);
  CHECK(result.exit_code == 1);
  CHECK(result.output_text.find("mutually exclusive") != std::string::npos);
 }
 const auto oversized = run_subprocess_capture_output({mmltk_cli_path(), "rfdetr", "train", "--request-json", std::string(65537, ' ')});
 CHECK(oversized.exit_code == 1);
 const auto malformed = run_train_options({"--request-json", "{broken"});
 CHECK(malformed.exit_code == 1);
 for (const auto scheduler : {"step", "cosine", "ultralytics-linear"}) {
  const auto parsed = run_train_options({"--optimizer", "sgd", "--lr-scheduler", scheduler, "--warmup-bias-lr", "0.1", "--nesterov"});
  CHECK(parsed.exit_code == 1);
  CHECK(parsed.output_text.find("requires --train-compiled") != std::string::npos);
 }
 const auto incompatible = run_train_options({"--optimizer", "adamw", "--lr-scheduler", "ultralytics-linear"});
 CHECK(incompatible.exit_code == 1);
 CHECK(incompatible.output_text.find("requires --train-compiled") == std::string::npos);
 const auto invalid = run_train_options({"--optimizer", "sgd", "--momentum", "0", "--nesterov"});
 CHECK(invalid.exit_code == 1);
 CHECK(invalid.output_text.find("requires --train-compiled") == std::string::npos);
 const auto help = run_train_options({"--help"});
 CHECK(help.output_text.find("--request-json") != std::string::npos);
 CHECK(help.output_text.find("--validation-lanes") != std::string::npos);
 CHECK(help.output_text.find("--unfreeze-encoder-last-epochs") != std::string::npos);
 CHECK(help.output_text.find("--disable-augmentation-last-epochs") != std::string::npos);
 CHECK(help.output_text.find("ultralytics-linear") != std::string::npos);
}
TEST_CASE("RF-DETR help keeps canonical usage for every command and alias", "[rfdetr][cli]") {
 for (const auto& [spelling, canonical] : std::array{
       std::array{"compile", "compile"}, std::array{"info", "info"}, std::array{"build-engine", "build-engine"}, std::array{"export-onnx", "export-onnx"}, std::array{"predict", "predict"},
       std::array{"evaluate", "evaluate"}, std::array{"eval", "evaluate"}, std::array{"val", "evaluate"}, std::array{"validate", "validate"}, std::array{"train", "train"},
       std::array{"normalize-weights", "normalize-weights"}
      }) {
  const auto result = run_subprocess_capture_output({mmltk_cli_path(), "rfdetr", spelling, "--help"});
  REQUIRE(result.exit_code == 0);
  CHECK(result.stdout_text.find(std::string("Usage: mmltk rfdetr ") + canonical + " [options]\n") != std::string::npos);
 }
}
TEST_CASE("training integer-list codecs retain assignment bounds and CSV emission", "[rfdetr][cli]") {
 namespace cli = mmltk::entrypoints::cli::rfdetr_options;
 namespace reflection = mmltk::frameworks::reflection;
 const auto accepted = reflection::parse<cli::TrainCliRequest>(std::array<std::string_view, 4>{"--numa-nodes", "-1,-1", "--device-ids", "0,2"}, cli::kTrainOptions);
 REQUIRE(accepted);
 CHECK((accepted->request.request.numa_nodes == std::vector<int>{-1, -1}));
 CHECK((accepted->request.request.device_ids == std::vector<int>{0, 2}));
 struct ListCase {
  std::vector<int> cli::TrainRequest::* member;
  const char* spelling;
  const char* text;
 };
 for (const auto& [member, spelling, text] : std::array{ListCase{&cli::TrainRequest::numa_nodes, "--numa-nodes", "-1,-1"}, ListCase{&cli::TrainRequest::device_ids, "--device-ids", "0,2"}}) {
  const auto descriptor = std::ranges::find(cli::kTrainOptions, std::string_view(spelling), &reflection::OptionDescriptor<cli::TrainCliRequest>::name);
  REQUIRE(descriptor != cli::kTrainOptions.end());
  std::vector<std::string> emitted;
  descriptor->emit(emitted, accepted->request, spelling, {}, descriptor->kind, false);
  CHECK((emitted == std::vector<std::string>{spelling, text}));
  auto state = accepted->request;
  const auto before = state.request.*member;
  for (const std::string_view invalid : {"", "0,", ",0", "0,,1", "-2", "2147483648", "0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16"}) {
   const auto failure = descriptor->assign(state, invalid, false, descriptor->constraint);
   REQUIRE_FALSE(failure);
   CHECK(failure.error().code == reflection::ParseErrorCode::InvalidValue);
   CHECK((state.request.*member == before));
  }
 }
 const auto duplicate = reflection::parse<cli::TrainCliRequest>(std::array<std::string_view, 2>{"--device-ids", "0,0"}, cli::kTrainOptions);
 REQUIRE_FALSE(duplicate);
 CHECK(duplicate.error().code == reflection::ParseErrorCode::InvalidValue);
}
TEST_CASE("Validation CLI lane limits share native request admission", "[rfdetr][cli][lanes]") {
 for (const auto& [command, option, required] : std::array{std::array{"validate", "--lanes", "requires --compiled"}, std::array{"train", "--validation-lanes", "requires --train-compiled"}}) {
  const auto accepted = run_subprocess_capture_output({mmltk_cli_path(), "rfdetr", command, option, "2"});
  CHECK(accepted.exit_code == 1);
  CHECK(accepted.output_text.find(required) != std::string::npos);
  const auto invalid = run_subprocess_capture_output({mmltk_cli_path(), "rfdetr", command, option, "0"});
  CHECK(invalid.exit_code == 1);
  CHECK(invalid.output_text.find(required) == std::string::npos);
  CHECK(invalid.output_text.find("unknown option") == std::string::npos);
 }
}
TEST_CASE("scratch CLI exposes the choice and keeps encoder launch paths internal", "[rfdetr][cli][encoder_pretraining]") {
 namespace cli = mmltk::entrypoints::cli::rfdetr_options;
 namespace reflection = mmltk::frameworks::reflection;
 const auto parsed = reflection::parse<cli::TrainCliRequest>(std::array<std::string_view, 3>{"--from-scratch", "--preset", "rf-detr-nano"}, cli::kTrainOptions);
 REQUIRE(parsed);
 CHECK(parsed->request.request.from_scratch);
 CHECK(parsed->request.request.preset_name == "rf-detr-nano");
 CHECK(parsed->request.request.encoder_weights_path.empty());
 const auto disabled = reflection::parse<cli::TrainCliRequest>(std::array<std::string_view, 1>{"--from-scratch=false"}, cli::kTrainOptions);
 REQUIRE(disabled);
 CHECK_FALSE(disabled->request.request.from_scratch);
 const auto hidden = reflection::parse<cli::TrainCliRequest>(std::array<std::string_view, 2>{"--encoder-weights-path", "/encoder"}, cli::kTrainOptions);
 CHECK_FALSE(hidden);
 const auto help = run_train_options({"--help"});
 CHECK(help.exit_code == 0);
 CHECK(help.output_text.find("--from-scratch") != std::string::npos);
 CHECK(help.output_text.find("Pretrained base encoder") != std::string::npos);
 CHECK(help.output_text.find("--encoder-weights-path") == std::string::npos);
 require_missing_training_input(run_train_options({"--from-scratch", "--preset", "rf-detr-nano"}));
 const auto exclusive = run_train_options({"--request-json", "{}", "--from-scratch"});
 CHECK(exclusive.exit_code == 1);
 CHECK(exclusive.output_text.find("mutually exclusive") != std::string::npos);
}
TEST_CASE("RF-DETR artifact command descriptors materialize explicit precision and optional calibration", "[rfdetr][cli][deployment]") {
 namespace cli = mmltk::entrypoints::cli::rfdetr_options;
 namespace reflection = mmltk::frameworks::reflection;
 namespace rf = mmltk::backend::models::rfdetr;
 const auto floating = reflection::parse<cli::BuildEngineRequest>(std::array<std::string_view, 4>{"--onnx", "input.onnx", "--output", "model.engine"}, cli::kBuildEngineOptions);
 REQUIRE(floating);
 CHECK(floating->request.deployment.precision == rf::DeploymentPrecision::Float16);
 CHECK_FALSE(floating->request.deployment.calibration);
 const auto supplied = reflection::parse<cli::BuildEngineRequest>(std::array<std::string_view, 5>{"--as-supplied", "--batch-size", "2", "--maximum-batch-size", "4"}, cli::kBuildEngineOptions);
 REQUIRE(supplied);
 CHECK(supplied->request.as_supplied);
 CHECK(supplied->request.deployment.batch_size == 2);
 CHECK(supplied->request.deployment.maximum_batch_size == 4);
 const auto mixed = reflection::parse<cli::ExportOnnxRequest>(
  std::array<std::string_view, 8>{"--calibration-path", "data.npy", "--precision", "MixedInt8Float16", "--calibration-source", "NormalizedArray", "--calibration-limit", "6"}, cli::kExportOnnxOptions);
 REQUIRE(mixed);
 REQUIRE(mixed->request.deployment.calibration);
 CHECK(mixed->request.deployment.precision == rf::DeploymentPrecision::MixedInt8Float16);
 CHECK(mixed->request.deployment.calibration->source == rf::CalibrationSource::NormalizedArray);
 CHECK(mixed->request.deployment.calibration->path == "data.npy");
 CHECK(mixed->request.deployment.calibration->image_limit == 6);
}
TEST_CASE("Native workflow precision and optional graph preparation have independent CLI paths", "[rfdetr][cli][deployment]") {
 namespace cli = mmltk::entrypoints::cli::rfdetr_options;
 namespace reflect = mmltk::frameworks::reflection;
 namespace rf = mmltk::backend::models::rfdetr;
 const auto check = []<class Request>(const auto& options, auto request) {
  using mmltk::backend::data::SourceTransfer;
  CHECK(reflect::help({}, {}, options).contains("--calibration-transfer  Compiled calibration transfer (Auto, DmaRequired, H2d, GdrCopy)"));
  const auto ordinary = reflect::parse<Request>(std::array<std::string_view, 2>{"--precision", "Float32"}, options);
  REQUIRE(ordinary);
  CHECK_FALSE(request(ordinary->request).deployment);
  CHECK(request(ordinary->request).precision == rf::ComputePrecision::Float32);
  std::vector<std::string> emitted;
  reflect::emit(emitted, ordinary->request, options);
  CHECK_FALSE(std::ranges::contains(emitted, std::string_view("--calibration-transfer")));
  const auto transfers = reflect::parse<Request>(std::array<std::string_view, 2>{"--calibration-transfer=DmaRequired", "--gdrcopy=false"}, options);
  REQUIRE(transfers);
  const auto& selected = request(transfers->request);
  CHECK(selected.source_transfer == SourceTransfer::H2d);
  REQUIRE(selected.deployment);
  REQUIRE(selected.deployment->calibration);
  CHECK(selected.deployment->calibration->source_transfer == SourceTransfer::DmaRequired);
  emitted.clear();
  reflect::emit(emitted, transfers->request, options);
  CHECK_FALSE(std::ranges::contains(emitted, std::string_view("--gdrcopy")));
  CHECK(std::ranges::contains_subrange(emitted, std::array<std::string_view, 2>{"--source-transfer", "h2d"}));
  CHECK(std::ranges::contains_subrange(emitted, std::array<std::string_view, 2>{"--calibration-transfer", "dma-required"}));
  const auto conflict = reflect::parse<Request>(std::array<std::string_view, 2>{"--source-transfer=Auto", "--gdrcopy"}, options);
  REQUIRE_FALSE(conflict);
  CHECK(conflict.error().code == reflect::ParseErrorCode::DuplicateOption);
  const auto fp = reflect::parse<Request>(std::array<std::string_view, 2>{"--deployment-precision", "Float16"}, options);
  REQUIRE(fp);
  REQUIRE(request(fp->request).deployment);
  CHECK_FALSE(request(fp->request).deployment->calibration);
  const auto mixed = reflect::parse<Request>(
   std::array<std::string_view, 8>{"--calibration-path", "/samples/data.npy", "--deployment-precision", "MixedInt8Float16", "--deployment-batch-size", "2", "--calibration-source", "NormalizedArray"},
   options);
  REQUIRE(mixed);
  const auto& build = request(mixed->request).deployment;
  REQUIRE(build);
  REQUIRE(build->calibration);
  CHECK(build->batch_size == 2);
  CHECK(build->calibration->source == rf::CalibrationSource::NormalizedArray);
  CHECK(build->calibration->path == "/samples/data.npy");
  CHECK_NOTHROW(build->validate());
 };
 check.template operator()<cli::TrainCliRequest>(cli::kTrainOptions, [](const auto& state) -> const auto& { return state.request; });
 check.template operator()<cli::PredictCliRequest>(cli::kPredictOptions, [](const auto& state) -> const auto& { return state.request; });
 check.template operator()<rf::ValidateRequest>(cli::kValidateOptions, std::identity{});
 using Kind = rf::InferenceArtifactKind;
 struct Backend {
  const char* input;
  std::optional<Kind> expected;
  const char* emitted;
 };
 const auto option = std::ranges::find(cli::kPredictOptions, std::string_view("--backend"), &reflect::OptionDescriptor<cli::PredictCliRequest>::name);
 REQUIRE(option != cli::kPredictOptions.end());
 for (const auto& backend :
  {Backend{"ONNX", Kind::Onnx, "onnx"}, Backend{"NaTiVe", Kind::Weights, "weights"}, Backend{"WEIGHTS", Kind::Weights, "weights"}, Backend{"TRT", Kind::TensorRt, "tensorrt"},
   Backend{"TensorRT", Kind::TensorRt, "tensorrt"}, Backend{"AUTO", {}, "auto"}}) {
  const auto parsed = reflect::parse<cli::PredictCliRequest>(std::array<std::string_view, 2>{"--backend", backend.input}, cli::kPredictOptions);
  REQUIRE(parsed);
  CHECK(parsed->request.request.backend == backend.expected);
  std::vector<std::string> emitted;
  option->emit(emitted, parsed->request, "--backend", {}, option->kind, false);
  CHECK((emitted == std::vector<std::string>{"--backend", backend.emitted}));
 }
 CHECK_FALSE(reflect::parse<cli::PredictCliRequest>(std::array<std::string_view, 2>{"--backend", "other"}, cli::kPredictOptions));
}
