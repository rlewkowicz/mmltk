#include "test_support/error_expectation_test_utils.hpp"
// RF-DETR command spelling coverage.
#include <algorithm>
#include <array>
#include <initializer_list>
#include <string>
#include <string_view>
#include <vector>
#include <catch2/catch_test_macros.hpp>
#include "backend/data/loading/data_loading_options.h"
#include "entrypoints/cli/tests/support/cli_path.h"
#include "entrypoints/cli/rfdetr_cli_options.h"
#include "frameworks/reflection/reflected_descriptors.h"
#include "test_support/process/subprocess_test_utils.hpp"

namespace {
using namespace mmltk::testsupport;
using Options = std::initializer_list<std::string_view>;

SubprocessResult run_command(std::string_view command, Options options = {}) {
  std::vector<std::string> arguments{mmltk_cli_path()};
  if (command != "bench")
    arguments.emplace_back("rfdetr");
  arguments.emplace_back(command);
  for (auto option : options)
    arguments.emplace_back(option);
  return run_subprocess_capture_output(arguments);
}

void require_output(const SubprocessResult& result, int status, Options messages) {
  CAPTURE(result.output_text);
  REQUIRE(result.exit_code == status);
  for (auto message : messages) {
    CAPTURE(message);
    REQUIRE(result.output_text.contains(message));
  }
}

TEST_CASE("test_evaluate_aliases_require_compiled", "[model][rfdetr][cli_aliases][cli]") {
  for (const char* alias : {"evaluate", "eval", "val"}) {
    CAPTURE(alias);
    require_output(run_command(alias), 1, {"rfdetr evaluate requires --compiled"});
  }
}

TEST_CASE("test_validate_still_routes_to_validate", "[model][rfdetr][cli_aliases][cli]") {
  require_output(run_command("validate"), 1, {"rfdetr validate requires --compiled"});
}

TEST_CASE("test_validate_help_lists_recompile_compile_options",
          "[model][rfdetr][cli_aliases][cli]") {
  const auto result = run_command("validate", {"--help"});
  require_output(result, 0, {"--recompile"});
  CHECK(result.output_text.contains("--resize-mode"));
  CHECK(result.output_text.contains("--candidate-count"));
  CHECK(result.output_text.contains("--lanes"));
  CHECK_FALSE(result.output_text.contains("--num-queries"));
  REQUIRE(result.output_text.contains("--compile-workers"));
  REQUIRE(result.output_text.contains("--compile-cuda-mask-batch-size"));
  REQUIRE(result.output_text.contains("--compile-cuda-device-id"));
}

TEST_CASE("test_top_level_help_lists_primary_commands", "[model][rfdetr][cli_aliases][cli]") {
  require_output(run_subprocess_capture_output({mmltk_cli_path(), "--help"}), 0,
                 {"compile", "bench", "info", "rfdetr"});
}

TEST_CASE("test_predict_help_lists_model_inputs", "[model][rfdetr][cli_aliases][cli]") {
  require_output(run_command("predict", {"--help"}), 0,
                 {"--compiled", "--output", "--weights", "--onnx", "--tensorrt"});
}

TEST_CASE("test_info_requires_exactly_one_model_input", "[model][rfdetr][cli_aliases][cli]") {
  require_output(run_command("info"), 1,
                 {"rfdetr info requires exactly one of --onnx or --tensorrt"});
}

TEST_CASE("test_normalize_weights_requires_paths", "[model][rfdetr][cli_aliases][cli]") {
  require_output(run_command("normalize-weights"), 1,
                 {"rfdetr normalize-weights requires --input and --output"});
}

TEST_CASE("test_train_help_lists_training_controls",
          "[model][rfdetr][cli_aliases][cli][training_supervision]") {
  const auto result = run_command("train", {"--help"});
  require_output(result, 0,
                 {"--optimizer", "--momentum", "--warmup-momentum", "adamw, muon, or sgd",
                  "fused AdamW backend", "AdamW only"});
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
    CAPTURE(option);
    REQUIRE(result.output_text.contains(option));
  }
  REQUIRE(result.output_text.contains("hungarian or match-free"));
  std::size_t previous = 0U;
  for (const std::string_view option :
       {"--aug-geometry-prob", "--aug-geometry-min-strength", "--aug-geometry-max-strength",
        "--aug-resize-prob", "--aug-resize-min-strength", "--aug-resize-max-strength",
        "--aug-color-prob", "--aug-color-min-strength", "--aug-color-max-strength",
        "--aug-noise-prob", "--aug-noise-min-strength", "--aug-noise-max-strength",
        "--aug-blur-prob", "--aug-blur-min-strength", "--aug-blur-max-strength",
        "--aug-occlusion-prob", "--aug-occlusion-min-strength", "--aug-occlusion-max-strength"}) {
    const auto position = result.output_text.find(option, previous);
    REQUIRE(position != std::string::npos);
    previous = position + option.size();
  }
}

TEST_CASE("test_train_assignment_spellings_parse_through_the_canonical_descriptor",
          "[model][rfdetr][cli_aliases][cli][training_supervision]") {
  for (const char* assignment : {"hungarian", "match-free"}) {
    require_output(run_command("train", {"--assignment", assignment}), 1,
                   {"requires --train-compiled"});
  }
  require_output(run_command("train", {"--assignment", "MatchFree"}), 1, {"--assignment"});
}

TEST_CASE("test_train_supervision_values_parse_as_one_nested_configuration",
          "[model][rfdetr][cli_aliases][cli][training_supervision]") {
  const auto enabled = run_command("train", {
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
  require_output(enabled, 1, {"requires --train-compiled"});
  require_output(run_command("train", {"--assignment", "hungarian", "--no-dn"}), 1,
                 {"requires --train-compiled"});
}

TEST_CASE("test_train_device_grammar_and_conflicts_are_preserved",
          "[model][rfdetr][cli_aliases][cli]") {
  for (const auto options : {
         Options{"--device-id", "0"},
         Options{"--device-ids", "0,2"},
       }) {
    require_output(run_command("train", options), 1, {"requires --train-compiled"});
  }
  for (const auto options : {
         Options{"--device-id", "0", "--device-ids", "0,2"},
         Options{"--device-ids", "0,2", "--device-id", "0"},
       }) {
    require_output(run_command("train", options), 1,
                   {"accepts only one of --device-id/--gpu or --device-ids"});
  }
  for (const auto value :
       {"0,,2", "0,0", "-1", "zero", "0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16"}) {
    require_output(run_command("train", {"--device-ids", value}), 1, {"--device-ids"});
  }
  const auto duplicate = run_command("train", {"--device-id", "0", "--device-id", "0"});
  REQUIRE(duplicate.output_text.contains("duplicate option"));
  const auto unknown = run_command("train", {"--unknown-train-option"});
  REQUIRE(unknown.output_text.contains("unknown option"));
}
}  // namespace

TEST_CASE("compiled image commands expose opt-in GDRCopy and reject the removed H2D flag",
          "[cli][transport]") {
  for (const auto command : {"bench", "train", "evaluate", "validate", "predict"}) {
    CAPTURE(command);
    const auto help = run_command(command, {"--help"});
    REQUIRE(help.exit_code == 0);
    CHECK(help.output_text.contains("--source-transfer"));
    CHECK(help.output_text.contains("--gdrcopy"));
    CHECK_FALSE(help.output_text.contains("--h2d-dataloader"));
    const auto removed = run_command(command, {"--h2d-dataloader"});
    CHECK(removed.exit_code != 0);
    CHECK(removed.output_text.contains("unknown option"));
  }
}

TEST_CASE("prediction CLI rejects an omitted JSON destination before model work",
          "[cli][prediction]") {
  const auto result =
      run_command("predict", {"--image", "/not-opened.png", "--weights", "/not-opened.pt"});
  CHECK(result.exit_code == 1);
  CHECK(result.output_text.contains("requires --output"));
}

TEST_CASE("Native prediction and evaluation retain compilation CLI spellings",
          "[rfdetr][cli][compilation]") {
  for (const char* command : {"predict", "evaluate"}) {
    const auto result = run_command(command, {"--help"});
    REQUIRE(result.exit_code == 0);
    CHECK(result.output_text.contains("--compile-mode"));
  }
}

TEST_CASE("Training JSON is mutually exclusive bounded and shares scalar recipe admission",
          "[rfdetr][cli][training]") {
  for (const auto options : {Options{"--request-json", "{}", "--epochs", "4"},
                             Options{"--optimizer", "sgd", "--request-json", "{}"},
                             Options{"--request-json", "{}", "--precision", "Float32"},
                             Options{"--request-json", "{}", "--epochs", "1"},
                             Options{"--request-json", "{}", "--nesterov=false"}}) {
    const auto result = run_command("train", options);
    CHECK(result.exit_code == 1);
    CHECK(result.output_text.contains("mutually exclusive"));
  }
  const auto oversized = run_command("train", {"--request-json", std::string(65537, ' ')});
  CHECK(oversized.exit_code == 1);
  const auto malformed = run_command("train", {"--request-json", "{broken"});
  CHECK(malformed.exit_code == 1);
  for (const auto scheduler : {"step", "cosine", "ultralytics-linear"}) {
    const auto parsed = run_command("train", {"--optimizer", "sgd", "--lr-scheduler", scheduler,
                                              "--warmup-bias-lr", "0.1", "--nesterov"});
    CHECK(parsed.exit_code == 1);
    CHECK(parsed.output_text.contains("requires --train-compiled"));
  }
  const auto incompatible =
      run_command("train", {"--optimizer", "adamw", "--lr-scheduler", "ultralytics-linear"});
  CHECK(incompatible.exit_code == 1);
  CHECK_FALSE(incompatible.output_text.contains("requires --train-compiled"));
  const auto invalid =
      run_command("train", {"--optimizer", "sgd", "--momentum", "0", "--nesterov"});
  CHECK(invalid.exit_code == 1);
  CHECK_FALSE(invalid.output_text.contains("requires --train-compiled"));
  const auto help = run_command("train", {"--help"});
  CHECK(help.output_text.contains("--request-json"));
  CHECK(help.output_text.contains("--validation-lanes"));
  CHECK(help.output_text.contains("--unfreeze-encoder-last-epochs"));
  CHECK(help.output_text.contains("--disable-augmentation-last-epochs"));
  CHECK(help.output_text.contains("ultralytics-linear"));
}

TEST_CASE("RF-DETR help keeps canonical usage for every command and alias", "[rfdetr][cli]") {
  for (const auto& [spelling, canonical] : std::array{
         std::array{"compile", "compile"}, std::array{"info", "info"},
         std::array{"build-engine", "build-engine"}, std::array{"export-onnx", "export-onnx"},
         std::array{"predict", "predict"}, std::array{"evaluate", "evaluate"},
         std::array{"eval", "evaluate"}, std::array{"val", "evaluate"},
         std::array{"validate", "validate"}, std::array{"train", "train"},
         std::array{"normalize-weights", "normalize-weights"}}) {
    CAPTURE(spelling);
    const auto result = run_command(spelling, {"--help"});
    REQUIRE(result.exit_code == 0);
    CHECK(result.stdout_text.contains(std::string("Usage: mmltk rfdetr ") + canonical +
                                      " [options]\n"));
  }
}

TEST_CASE("training integer-list codecs retain assignment bounds and CSV emission",
          "[rfdetr][cli]") {
  namespace cli = mmltk::entrypoints::cli::rfdetr_options;
  namespace reflection = mmltk::frameworks::reflection;

  struct ListCase {
    std::vector<int> cli::TrainRequest::* member;
    const char* spelling;
    const char* text;
    std::vector<int> expected;
  };

  const std::array lists{
    ListCase{&cli::TrainRequest::numa_nodes, "--numa-nodes", "-1,-1", {-1, -1}},
    ListCase{&cli::TrainRequest::device_ids, "--device-ids", "0,2", {0, 2}},
    ListCase{&cli::TrainRequest::worker_devices, "--worker-devices", "1,1,-1", {1, 1, -1}},
    ListCase{&cli::TrainRequest::rank_batches, "--rank-batches", "-1,3,3", {-1, 3, 3}},
    ListCase{&cli::TrainRequest::rank_caps, "--rank-caps", "5,-1,5", {5, -1, 5}},
  };
  std::array<std::string_view, 2U * lists.size()> arguments{};
  auto argument = arguments.begin();
  for (const auto& list : lists) {
    *argument++ = list.spelling;
    *argument++ = list.text;
  }
  const auto accepted = reflection::parse<cli::TrainCliRequest>(arguments, cli::kTrainOptions);
  REQUIRE(accepted);
  const cli::TrainCliRequest empty{};
  const std::vector<int> full{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
  const std::string full_text = "0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15";
  const auto overflow = full_text + ",16";
  auto next = cli::kTrainOptions.begin();
  for (const auto& [member, spelling, text, expected] : lists) {
    CAPTURE(spelling);
    CHECK((accepted->request.request.*member == expected));
    const auto descriptor =
        std::ranges::find(next, cli::kTrainOptions.end(), std::string_view(spelling),
                          &reflection::OptionDescriptor<cli::TrainCliRequest>::name);
    REQUIRE(descriptor != cli::kTrainOptions.end());
    next = descriptor + 1;
    CHECK(descriptor->group == "Execution");
    CHECK(descriptor->constraint.maximum_items == full.size());
    const auto repeated = reflection::parse<cli::TrainCliRequest>(
        std::array<std::string_view, 4>{spelling, text, spelling, text}, cli::kTrainOptions);
    check_error_code(repeated, reflection::ParseErrorCode::DuplicateOption);
    std::vector<std::string> emitted;
    descriptor->emit(emitted, empty, descriptor->name, {}, descriptor->kind, true);
    CHECK(emitted.empty());
    descriptor->emit(emitted, accepted->request, descriptor->name, {}, descriptor->kind, false);
    CHECK((emitted == std::vector<std::string>{spelling, text}));
    auto state = accepted->request;
    const auto reject = [&](std::string_view invalid, std::string_view detail) {
      CAPTURE(invalid);
      const auto failure = descriptor->assign(state, invalid, false, descriptor->constraint);
      check_error_code(failure, reflection::ParseErrorCode::InvalidValue);
      CHECK(failure.error().token == invalid);
      CHECK(std::string_view(failure.error().what()) == detail);
      CHECK(state.request == accepted->request.request);
      CHECK(state.request_json == accepted->request.request_json);
    };
    const bool devices = member == &cli::TrainRequest::device_ids;
    const auto detail = devices ? "--device-ids requires unique non-negative integers"
                                : "expected a signed integer list with entries >= -1";
    for (const std::string_view invalid : {"", "0,", ",0", "0,,1", "-2", "1,-2", "2147483648"})
      reject(invalid, detail);
    if (devices) {
      reject("-1", detail);
      reject("0,0", detail);
    }
    reject(overflow, "integer list exceeds the selected-device capacity");
    REQUIRE(descriptor->assign(state, full_text, false, descriptor->constraint));
    CHECK((state.request.*member == full));
  }
  const auto duplicate = reflection::parse<cli::TrainCliRequest>(
      std::array<std::string_view, 2>{"--device-ids", "0,0"}, cli::kTrainOptions);
  check_error_code(duplicate, reflection::ParseErrorCode::InvalidValue);
}

TEST_CASE("Validation CLI lane limits share native request admission", "[rfdetr][cli][lanes]") {
  for (const auto& [command, option, required] :
       std::array{std::array{"validate", "--lanes", "requires --compiled"},
                  std::array{"train", "--validation-lanes", "requires --train-compiled"}}) {
    const auto accepted = run_command(command, {option, "2"});
    CHECK(accepted.exit_code == 1);
    CHECK(accepted.output_text.contains(required));
    const auto invalid = run_command(command, {option, "0"});
    CHECK(invalid.exit_code == 1);
    CHECK_FALSE(invalid.output_text.contains(required));
    CHECK_FALSE(invalid.output_text.contains("unknown option"));
  }
}

TEST_CASE("scratch CLI exposes the choice and keeps encoder launch paths internal",
          "[rfdetr][cli][encoder_pretraining]") {
  namespace cli = mmltk::entrypoints::cli::rfdetr_options;
  namespace reflection = mmltk::frameworks::reflection;
  const auto parsed = reflection::parse<cli::TrainCliRequest>(
      std::array<std::string_view, 3>{"--from-scratch", "--preset", "rf-detr-nano"},
      cli::kTrainOptions);
  REQUIRE(parsed);
  CHECK(parsed->request.request.from_scratch);
  CHECK(parsed->request.request.preset_name == "rf-detr-nano");
  CHECK(parsed->request.request.encoder_weights_path.empty());
  const auto disabled = reflection::parse<cli::TrainCliRequest>(
      std::array<std::string_view, 1>{"--from-scratch=false"}, cli::kTrainOptions);
  REQUIRE(disabled);
  CHECK_FALSE(disabled->request.request.from_scratch);
  const auto hidden = reflection::parse<cli::TrainCliRequest>(
      std::array<std::string_view, 2>{"--encoder-weights-path", "/encoder"}, cli::kTrainOptions);
  CHECK_FALSE(hidden);
  const auto help = run_command("train", {"--help"});
  CHECK(help.exit_code == 0);
  CHECK(help.output_text.contains("--from-scratch"));
  CHECK(help.output_text.contains("Pretrained base encoder"));
  CHECK_FALSE(help.output_text.contains("--encoder-weights-path"));
  require_output(run_command("train", {"--from-scratch", "--preset", "rf-detr-nano"}), 1,
                 {"requires --train-compiled"});
  const auto exclusive = run_command("train", {"--request-json", "{}", "--from-scratch"});
  CHECK(exclusive.exit_code == 1);
  CHECK(exclusive.output_text.contains("mutually exclusive"));
}

TEST_CASE(
    "RF-DETR artifact command descriptors materialize explicit precision and optional calibration",
    "[rfdetr][cli][deployment]") {
  namespace cli = mmltk::entrypoints::cli::rfdetr_options;
  namespace reflection = mmltk::frameworks::reflection;
  namespace rf = mmltk::backend::models::rfdetr;
  const auto floating = reflection::parse<cli::BuildEngineRequest>(
      std::array<std::string_view, 4>{"--onnx", "input.onnx", "--output", "model.engine"},
      cli::kBuildEngineOptions);
  REQUIRE(floating);
  CHECK(floating->request.deployment.precision == rf::DeploymentPrecision::Float16);
  CHECK_FALSE(floating->request.deployment.calibration);
  const auto supplied = reflection::parse<cli::BuildEngineRequest>(
      std::array<std::string_view, 5>{"--as-supplied", "--batch-size", "2", "--maximum-batch-size",
                                      "4"},
      cli::kBuildEngineOptions);
  REQUIRE(supplied);
  CHECK(supplied->request.as_supplied);
  CHECK(supplied->request.deployment.batch_size == 2);
  CHECK(supplied->request.deployment.maximum_batch_size == 4);
  const auto mixed = reflection::parse<cli::ExportOnnxRequest>(
      std::array<std::string_view, 8>{"--calibration-path", "data.npy", "--precision",
                                      "MixedInt8Float16", "--calibration-source", "NormalizedArray",
                                      "--calibration-limit", "6"},
      cli::kExportOnnxOptions);
  REQUIRE(mixed);
  REQUIRE(mixed->request.deployment.calibration);
  CHECK(mixed->request.deployment.precision == rf::DeploymentPrecision::MixedInt8Float16);
  CHECK(mixed->request.deployment.calibration->source == rf::CalibrationSource::NormalizedArray);
  CHECK(mixed->request.deployment.calibration->path == "data.npy");
  CHECK(mixed->request.deployment.calibration->image_limit == 6);
}

TEST_CASE("Native workflow precision and optional graph preparation have independent CLI paths",
          "[rfdetr][cli][deployment]") {
  namespace cli = mmltk::entrypoints::cli::rfdetr_options;
  namespace reflect = mmltk::frameworks::reflection;
  namespace rf = mmltk::backend::models::rfdetr;
  const auto check = []<class Request>(const auto& options, auto request) {
    using mmltk::backend::data::SourceTransfer;
    CHECK(reflect::help({}, {}, options)
              .contains("--calibration-transfer  Compiled calibration transfer (Auto, DmaRequired, "
                        "H2d, GdrCopy)"));
    const auto ordinary =
        reflect::parse<Request>(std::array<std::string_view, 2>{"--precision", "Float32"}, options);
    REQUIRE(ordinary);
    CHECK_FALSE(request(ordinary->request).deployment);
    CHECK(request(ordinary->request).precision == rf::ComputePrecision::Float32);
    std::vector<std::string> emitted;
    reflect::emit(emitted, ordinary->request, options);
    CHECK_FALSE(std::ranges::contains(emitted, std::string_view("--calibration-transfer")));
    const auto transfers = reflect::parse<Request>(
        std::array<std::string_view, 2>{"--calibration-transfer=DmaRequired", "--gdrcopy=false"},
        options);
    REQUIRE(transfers);
    const auto& selected = request(transfers->request);
    CHECK(selected.source_transfer == SourceTransfer::H2d);
    REQUIRE(selected.deployment);
    REQUIRE(selected.deployment->calibration);
    CHECK(selected.deployment->calibration->source_transfer == SourceTransfer::DmaRequired);
    emitted.clear();
    reflect::emit(emitted, transfers->request, options);
    CHECK_FALSE(std::ranges::contains(emitted, std::string_view("--gdrcopy")));
    CHECK(std::ranges::contains_subrange(
        emitted, std::array<std::string_view, 2>{"--source-transfer", "h2d"}));
    CHECK(std::ranges::contains_subrange(
        emitted, std::array<std::string_view, 2>{"--calibration-transfer", "dma-required"}));
    const auto conflict = reflect::parse<Request>(
        std::array<std::string_view, 2>{"--source-transfer=Auto", "--gdrcopy"}, options);
    check_error_code(conflict, reflect::ParseErrorCode::DuplicateOption);
    const auto fp = reflect::parse<Request>(
        std::array<std::string_view, 2>{"--deployment-precision", "Float16"}, options);
    REQUIRE(fp);
    REQUIRE(request(fp->request).deployment);
    CHECK_FALSE(request(fp->request).deployment->calibration);
    const auto mixed = reflect::parse<Request>(
        std::array<std::string_view, 8>{
          "--calibration-path", "/samples/data.npy", "--deployment-precision", "MixedInt8Float16",
          "--deployment-batch-size", "2", "--calibration-source", "NormalizedArray"},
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
  check.template operator()<cli::TrainCliRequest>(
      cli::kTrainOptions, [](const auto& state) -> const auto& { return state.request; });
  check.template operator()<cli::PredictCliRequest>(
      cli::kPredictOptions, [](const auto& state) -> const auto& { return state.request; });
  check.template operator()<rf::ValidateRequest>(cli::kValidateOptions, std::identity{});
  using Kind = rf::InferenceArtifactKind;

  struct Backend {
    const char* input;
    std::optional<Kind> expected;
    const char* emitted;
  };

  const auto option = std::ranges::find(cli::kPredictOptions, std::string_view("--backend"),
                                        &reflect::OptionDescriptor<cli::PredictCliRequest>::name);
  REQUIRE(option != cli::kPredictOptions.end());
  for (const auto& backend :
       {Backend{"ONNX", Kind::Onnx, "onnx"}, Backend{"NaTiVe", Kind::Weights, "weights"},
        Backend{"WEIGHTS", Kind::Weights, "weights"}, Backend{"TRT", Kind::TensorRt, "tensorrt"},
        Backend{"TensorRT", Kind::TensorRt, "tensorrt"}, Backend{"AUTO", {}, "auto"}}) {
    const auto parsed = reflect::parse<cli::PredictCliRequest>(
        std::array<std::string_view, 2>{"--backend", backend.input}, cli::kPredictOptions);
    REQUIRE(parsed);
    CHECK(parsed->request.request.backend == backend.expected);
    std::vector<std::string> emitted;
    option->emit(emitted, parsed->request, "--backend", {}, option->kind, false);
    CHECK((emitted == std::vector<std::string>{"--backend", backend.emitted}));
  }
  CHECK_FALSE(reflect::parse<cli::PredictCliRequest>(
      std::array<std::string_view, 2>{"--backend", "other"}, cli::kPredictOptions));
}
