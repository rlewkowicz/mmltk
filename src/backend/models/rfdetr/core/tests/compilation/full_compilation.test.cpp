#include "training_fixture.h"
#include "backend/ml/torch/tests/tensor_fixture.h"
#include "backend/ml/cuda/torch_autocast_scope.h"
#include "layers/detail/modules_technical.h"
#include "model.h"
#include "class_layout.h"
#include "backend/data/catalog/class_catalog.h"
#include "model_config_fixture.h"
#include "backend/models/rfdetr/contract/preset_catalog.h"
#include "test_support/error_expectation_test_utils.hpp"
#include "test_support/gpu/cuda_test_utils.hpp"
#include <ATen/CPUGeneratorImpl.h>
#include <ATen/cuda/CUDAGeneratorImpl.h>
#include <torch/csrc/jit/ir/ir.h>
#include <torch/csrc/jit/runtime/graph_executor.h>
#include <array>
#include <cmath>
#include <string_view>
#include <vector>

// CLEANUP-IGNORE: File-local namespace aliases contain no shared executable behavior.
namespace {
using mmltk::backend::ml::testsupport::independent_leaf;
namespace rf = mmltk::backend::models::rfdetr;
namespace fixture = mmltk::backend::ml::testsupport;
using Access = rf::test_support::FullTraceTestAccess;

rf::NativeRfDetrConfig compilation_config(bool masks = false) {
  auto config = rf::test_support::two_layer_config();
  config.task = masks ? rf::ModelTask::Segmentation : rf::ModelTask::Detection;
  return config;
}

bool contains_operation(const torch::jit::Block* block, std::string_view operation) {
  for (const auto* node : block->nodes()) {
    if (node->kind().toQualString() == operation)
      return true;
    for (const auto* child : node->blocks())
      if (contains_operation(child, operation))
        return true;
    if (node->hasAttribute(torch::jit::attr::Subgraph) &&
        contains_operation(node->g(torch::jit::attr::Subgraph)->block(), operation))
      return true;
  }
  return false;
}

void require_native_operations(const std::shared_ptr<torch::jit::Graph>& graph, bool masks) {
  REQUIRE(graph);
  REQUIRE(contains_operation(graph->block(), "mmltk::ms_deform_attn"));
  if (masks)
    REQUIRE(contains_operation(graph->block(), "mmltk::segmentation_depthwise"));
}

std::vector<torch::Tensor> prediction_tensors(const rf::ModelOutputs& outputs) {
  std::vector<torch::Tensor> result;
  outputs.for_each_layer([&](rf::CriterionLayer, const rf::OutputLayer& layer) {
    result.push_back(layer.pred_logits);
    result.push_back(layer.pred_boxes);
    if (layer.pred_masks)
      result.push_back(*layer.pred_masks);
    if (layer.pred_keypoints)
      result.push_back(*layer.pred_keypoints);
    if (layer.sparse_pred_masks) {
      result.push_back(layer.sparse_pred_masks->spatial_features);
      result.push_back(layer.sparse_pred_masks->query_features);
      result.push_back(layer.sparse_pred_masks->bias);
    }
  });
  return result;
}

void compare_tensor(const torch::Tensor& actual, const torch::Tensor& expected,
                    c10::ScalarType precision) {
  REQUIRE(actual.sizes() == expected.sizes());
  REQUIRE(actual.scalar_type() == expected.scalar_type());
  REQUIRE(torch::equal(torch::isfinite(actual), torch::isfinite(expected)));
  const double tolerance = precision == torch::kFloat32   ? 4e-4
                           : precision == torch::kFloat16 ? 4e-3
                                                          : .02;
  const auto difference =
      (actual.detach().to(torch::kFloat64) - expected.detach().to(torch::kFloat64)).abs();
  CAPTURE(difference.max().item<double>(), expected.detach().abs().max().item<double>(), precision);
  CHECK(torch::allclose(actual, expected, tolerance, tolerance));
}

torch::Tensor prediction_vjp(const rf::ModelOutputs& actual, const rf::ModelOutputs& expected,
                             c10::ScalarType dtype, bool use_actual) {
  REQUIRE(actual.aux_outputs.size() == expected.aux_outputs.size());
  REQUIRE(actual.enc_outputs.has_value() == expected.enc_outputs.has_value());
  const auto observed = prediction_tensors(actual), reference = prediction_tensors(expected);
  REQUIRE(observed.size() == reference.size());
  auto total = torch::zeros({}, reference.front().options().dtype(torch::kFloat32));
  for (std::size_t index = 0; index < observed.size(); ++index) {
    if (use_actual)
      compare_tensor(observed[index], reference[index], dtype);
    const auto& tensor = use_actual ? observed[index] : reference[index];
    const auto cotangent =
        torch::sin(torch::arange(tensor.numel(), tensor.options().dtype(torch::kFloat32)) +
                   static_cast<double>(index))
            .reshape(tensor.sizes()) /
        tensor.numel();
    total = total + (tensor.to(torch::kFloat32) * cotangent).sum();
  }
  return total;
}

TEST_CASE(
    "Full CUDA traces preserve every prediction head and fixed-vector derivatives through "
    "replacement",
    "[rfdetr][compilation][gpu]") {
  MMLTK_SKIP_IF_NO_CUDA("CUDA unavailable; full production-kernel parity remains unverified");
  // CLEANUP-IGNORE: Device/precision loop headers lead to different model and matcher test bodies.
  const fixture::FullMatrixPrecision full_precision;
  for (const auto& [device, dtype] : fixture::available_amp_precisions()) {
    if (!device.is_cuda())
      continue;
    for (const bool masks : {false, true}) {
      CAPTURE(dtype, masks);
      const auto config = compilation_config(masks);
      torch::manual_seed(428);
      rf::NativeRfDetrModel eager(config);
      torch::manual_seed(428);
      rf::NativeRfDetrModel compiled(config);
      eager.to(device);
      compiled.to(device);
      eager.train();
      auto generator = at::cuda::detail::getDefaultCUDAGenerator(device.index());
      auto cpu_generator = at::detail::getDefaultCPUGenerator();
      const auto cpu_state = cpu_generator.get_state(), cuda_state = generator.get_state();
      compiled.optimize_for_inference(2, true, rf::CompilationMode::kFullTrace);
      CHECK(torch::equal(cpu_state, cpu_generator.get_state()));
      CHECK(torch::equal(cuda_state, generator.get_state()));
      CHECK_FALSE(Access::identity(compiled, true));
      CHECK_FALSE(Access::reference_attention(compiled));
      auto image = torch::rand({2, 3, 64, 64}, torch::TensorOptions().device(device))
                       .set_requires_grad(true);
      auto traced_image = independent_leaf(image);
      std::vector<torch::Tensor> eager_losses, compiled_losses;
      std::shared_ptr<torch::jit::Graph> retained_graph;
      for (int invocation = 0; invocation < 5; ++invocation) {
        CAPTURE(invocation);
        mmltk::backend::ml::cuda::TorchAutocastScope amp(dtype != torch::kFloat32, dtype);
        const auto before = generator.get_state();
        const auto expected = eager.forward({image + invocation * .013, {}}, masks);
        const auto after = generator.get_state();
        generator.set_state(before);
        const auto actual = compiled.forward({traced_image + invocation * .013, {}}, masks);
        REQUIRE(torch::equal(after, generator.get_state()));
        REQUIRE(actual.aux_outputs.size() == 1);
        REQUIRE(actual.enc_outputs);
        CHECK(actual.main.sparse_pred_masks.has_value() == masks);
        eager_losses.push_back(prediction_vjp(actual, expected, dtype, false));
        compiled_losses.push_back(prediction_vjp(actual, expected, dtype, true));
        const auto graph = Access::graph(compiled, true);
        require_native_operations(graph, masks);
        if (invocation == 4) {
          const auto executed = torch::jit::lastExecutedOptimizedGraph();
          require_native_operations(executed, masks);
        }
        if (retained_graph)
          CHECK(graph == retained_graph);
        retained_graph = graph;
      }
      // A new preparation records while earlier recorded and optimized results
      // are still live. Both generations must remain differentiable.
      compiled.optimize_for_inference(1, true, rf::CompilationMode::kFullTrace);
      {
        mmltk::backend::ml::cuda::TorchAutocastScope amp(dtype != torch::kFloat32, dtype);
        const auto expected = eager.forward({image.narrow(0, 0, 1), {}}, masks);
        const auto actual = compiled.forward({traced_image.narrow(0, 0, 1), {}}, masks);
        eager_losses.push_back(prediction_vjp(actual, expected, dtype, false));
        compiled_losses.push_back(prediction_vjp(actual, expected, dtype, true));
      }
      CHECK(Access::graph(compiled, true) != retained_graph);
      compiled.invalidate_compilation();
      retained_graph.reset();
      for (std::size_t index = 0; index < eager_losses.size(); ++index) {
        eager_losses[index].backward();
        compiled_losses[index].backward();
      }
      compare_tensor(traced_image.grad(), image.grad(), dtype);
      const auto actual_parameters = compiled.named_parameters();
      for (const auto& item : eager.named_parameters()) {
        CAPTURE(item.key());
        const auto& actual = actual_parameters[item.key()];
        REQUIRE(actual.grad().defined() == item.value().grad().defined());
        if (actual.grad().defined())
          compare_tensor(actual.grad(), item.value().grad(), dtype);
      }
    }
  }
}

TEST_CASE(
    "Final inference projections preserve full predictions across compilation modes and batch "
    "tails",
    "[rfdetr][compilation][gpu]") {
  MMLTK_SKIP_IF_NO_CUDA();
  const fixture::FullMatrixPrecision precision;
  torch::NoGradGuard no_grad;
  for (const auto preset :
       {"rf-detr-nano", "rf-detr-seg-nano", "rf-detr-keypoint-preview", "rf-detr-atto"}) {
    auto config = rf::test_support::small_preset_config(preset);
    config.group_detr = 2;
    config.aux_loss = true;
    if (config.dec_layers > 0)
      config.dec_layers = 2;
    if (config.has_keypoints()) {
      config.num_classes = 4;
      config.keypoints_per_class = {2, 0, 1};
    }
    if (config.has_masks())
      config.lite_refpoint_refine = false;
    rf::NativeRfDetrModel model(config);
    // Nonzero refinements make using the wrong layer's reference observable.
    model.named_parameters()["bbox_embed.layers.2.bias"].fill_(.08);
    if (config.has_keypoints())
      model.named_parameters()["keypoint_embed.layers.2.weight"].normal_(0., .02);
    model.to(torch::Device(torch::kCUDA, 0));
    model.eval();
    const auto images = torch::rand({2, 3, config.resolution, config.resolution},
                                    torch::TensorOptions().device(torch::kCUDA));
    const auto full = model.forward({images, {}}, config.has_masks());
    const auto tail = images.narrow(0, 0, 1);
    const auto tail_full = model.forward({tail, {}}, config.has_masks());
    const auto verify = [&](const torch::Tensor& input, rf::ModelOutputSelection selection,
                            bool masks, const rf::ModelOutputs& reference) {
      const auto actual = model.forward({input, {}}, masks, selection);
      auto expected = reference;
      if (selection == rf::ModelOutputSelection::Final) {
        expected.aux_outputs.clear();
        expected.enc_outputs.reset();
        CHECK_FALSE(actual.main.query_features);
        CHECK_FALSE(actual.main.query_layout);
      }
      if (!masks)
        expected.main.pred_masks.reset();
      CHECK_FALSE(actual.denoising);
      CHECK(actual.aux_outputs.size() == expected.aux_outputs.size());
      CHECK(actual.enc_outputs.has_value() == expected.enc_outputs.has_value());
      const auto predictions = prediction_tensors(actual), values = prediction_tensors(expected);
      REQUIRE(predictions.size() == values.size());
      for (std::size_t index = 0; index < values.size(); ++index)
        compare_tensor(predictions[index], values[index], torch::kFloat32);
    };
    using Selection = rf::ModelOutputSelection;
    for (const auto mode : {rf::CompilationMode::kNone, rf::CompilationMode::kSelective,
                            rf::CompilationMode::kFullTrace}) {
      CAPTURE(preset, mode);
      model.optimize_for_inference(2, false, mode);
      verify(images, Selection::Full, config.has_masks(), full);
      verify(images, Selection::Final, config.has_masks(), full);
      verify(images, Selection::Full, config.has_masks(), full);
      // Arm a final-output trace as the admitted signature, then exercise both
      // its replay and incompatible mask/output/partial-batch layouts.
      model.invalidate_compilation();
      verify(images, Selection::Final, config.has_masks(), full);
      if (mode == rf::CompilationMode::kFullTrace)
        REQUIRE(Access::graph(model, false));
      if (config.has_masks())
        verify(images, Selection::Final, false, full);
      verify(tail, Selection::Final, config.has_masks(), tail_full);
      verify(images, Selection::Full, config.has_masks(), full);
      verify(images, Selection::Final, config.has_masks(), full);
    }
  }
}

TEST_CASE("Full model admission retains mode tails live weights and ordinary geometry errors",
          "[rfdetr][compilation][gpu]") {
  MMLTK_SKIP_IF_NO_CUDA("CUDA unavailable; full trace guards remain unverified");
  const fixture::FullMatrixPrecision precision;
  rf::NativeRfDetrModel model(compilation_config(true));
  model.to(torch::Device(torch::kCUDA, 0));
  model.optimize_for_inference(2, true, rf::CompilationMode::kFullTrace);
  const auto options = torch::TensorOptions().device(torch::kCUDA);
  const auto input = torch::rand({2, 3, 64, 64}, options);
  const auto tail = input.narrow(0, 0, 1);
  static_cast<void>(model.forward({tail, {}}, true));
  CHECK_FALSE(Access::identity(model, true));
  const auto initial = model.forward({input, {}}, true);
  auto graph = Access::graph(model, true);
  REQUIRE(graph);
  // Different input dtype and input/ambient gradient policy take the checked
  // ordinary path while preserving the admitted FP32 training graph.
  compare_tensor(
      model.forward({input.to(torch::kFloat16), {}}, true).main.pred_logits,
      model.forward({input.to(torch::kFloat16).to(torch::kFloat32), {}}, true).main.pred_logits,
      torch::kFloat32);
  CHECK(Access::graph(model, true) == graph);
  auto differentiable_input = independent_leaf(input);
  CHECK(model.forward({differentiable_input, {}}, true).main.pred_logits.requires_grad());
  CHECK(Access::graph(model, true) == graph);
  {
    torch::NoGradGuard no_grad;
    CHECK_FALSE(model.forward({input, {}}, true).main.pred_logits.requires_grad());
    CHECK(Access::graph(model, true) == graph);
  }
  const auto no_masks = model.forward({input, {}}, false);
  for (const auto* layer : rf::testsupport::three_output_layers(no_masks)) {
    CHECK_FALSE(layer->pred_masks);
    CHECK_FALSE(layer->sparse_pred_masks);
  }
  CHECK(Access::graph(model, true) == graph);
  const auto mask = torch::zeros({2, 64, 64}, options.dtype(torch::kBool));
  static_cast<void>(model.forward({input, mask}, true));
  CHECK(Access::graph(model, true) == graph);
  {
    torch::NoGradGuard no_grad;
    model.named_parameters()["class_embed.bias"].add_(.5);
  }
  const auto updated = model.forward({input, {}}, true);
  CHECK(torch::allclose(updated.main.pred_logits, initial.main.pred_logits + .5, 2e-4, 2e-4));
  CHECK(Access::graph(model, true) == graph);
  // Direct requires_grad changes must invalidate even without an owner call.
  for (auto& parameter : model.parameters())
    parameter.set_requires_grad(false);
  const auto frozen = model.forward({input, {}}, true);
  CHECK_FALSE(frozen.main.pred_logits.requires_grad());
  // CLEANUP-IGNORE: The graph identity is checked and recaptured after separate live-gradient admission changes.
  CHECK(Access::graph(model, true) != graph);
  graph = Access::graph(model, true);
  model.named_parameters()["class_embed.weight"].set_requires_grad(true);
  CHECK(model.forward({input, {}}, true).main.pred_logits.requires_grad());
  // CLEANUP-IGNORE: The graph identity is checked and recaptured after separate live-gradient admission changes.
  CHECK(Access::graph(model, true) != graph);
  graph = Access::graph(model, true);
  model.optimize_for_inference(3, true, rf::CompilationMode::kFullTrace);
  REQUIRE_THROWS(model.forward({torch::rand({3, 3, 96, 96}, options), {}}, true));
  CHECK(Access::graph(model, true) == graph);
  CHECK_NOTHROW(model.forward({input, {}}, true));
  model.optimize_for_inference(2, false, rf::CompilationMode::kFullTrace);
  {
    torch::NoGradGuard no_grad;
    const auto eval = model.forward({input, {}}, true);
    REQUIRE(eval.main.pred_masks);
    CHECK_FALSE(eval.main.sparse_pred_masks);
    CHECK(eval.main.pred_logits.size(1) == model.config().num_queries);
    REQUIRE(Access::graph(model, false));
    CHECK(Access::graph(model, true) == graph);
    CHECK(model.forward({tail, {}}, true).main.pred_logits.size(0) == 1);
    REQUIRE_THROWS(model.forward({torch::rand({2, 3, 96, 96}, options), {}}, true));
  }
  model.train();
  CHECK(model.forward({input, {}}, true).main.pred_logits.size(1) ==
        model.config().num_queries * model.config().group_detr);
  model.set_force_pytorch_deformable_attn(true);
  CHECK_FALSE(Access::graph(model, true));
  CHECK_FALSE(Access::graph(model, false));
  static_cast<void>(model.forward({input, {}}, true));
  CHECK_FALSE(contains_operation(Access::graph(model, true)->block(), "mmltk::ms_deform_attn"));
}

TEST_CASE("Lazy FullTrace rejects target-dependent supervision before recording",
          "[rfdetr][compilation]") {
  for (const bool match_free : {false, true}) {
    auto config = compilation_config();
    config.training_supervision.assignment =
        match_free ? rf::TrainAssignmentKind::MatchFree : rf::TrainAssignmentKind::Hungarian;
    config.training_supervision.denoising.enabled = !match_free;
    const auto layout = rf::native_training_class_layout(
        mmltk::backend::data::catalog::ClassCatalog({"first", "second"}));
    rf::NativeRfDetrModel model(config, layout);
    model.initialize_training_supervision(128);
    model.optimize_for_inference(1, true, rf::CompilationMode::kFullTrace);
    CHECK_FALSE(Access::graph(model, true));
    const rf::NestedTensor input{torch::zeros({1, 3, 64, 64}), {}};
    mmltk::testsupport::expect_runtime_error_contains(
        [&] {
          if (match_free)
            static_cast<void>(model.forward_for_match_free(input));
          else
            static_cast<void>(model.forward_with_denoising(input, {}, {128, 0, 0, 0}));
        },
        "full-trace RF-DETR cannot");
    CHECK_FALSE(Access::graph(model, true));
  }
}
}  // namespace

TEST_CASE("New backbone and joint families execute every compilation mode with real derivatives",
          "[rfdetr][compilation][gpu]") {
  MMLTK_SKIP_IF_NO_CUDA("CUDA unavailable; native family compilation remains unverified");
  const fixture::FullMatrixPrecision precision;
  const torch::Device device(torch::kCUDA, 0);
  for (const auto preset :
       {"rf-detr-xlarge", "rf-detr-atto", "rf-detr-femto", "rf-detr-keypoint-preview"}) {
    auto config = rf::test_support::small_preset_config(preset);
    config.group_detr = 2;
    if (config.has_keypoints()) {
      config.num_classes = 4;
      config.keypoints_per_class = {2, 0, 1};
    }
    for (const auto mode : {rf::CompilationMode::kNone, rf::CompilationMode::kSelective,
                            rf::CompilationMode::kFullTrace}) {
      CAPTURE(preset, mode);
      torch::manual_seed(918);
      rf::NativeRfDetrModel eager(config);
      torch::manual_seed(918);
      rf::NativeRfDetrModel compiled(config);
      if (config.has_keypoints()) {
        torch::NoGradGuard guard;
        const auto weight = eager.named_parameters()["keypoint_embed.layers.2.weight"];
        const auto values =
            torch::sin(torch::arange(weight.numel(), weight.options())).reshape(weight.sizes()) *
            .02;
        weight.copy_(values);
        compiled.named_parameters()["keypoint_embed.layers.2.weight"].copy_(values);
      }
      eager.to(device);
      compiled.to(device);
      eager.train();
      compiled.optimize_for_inference(1, true, mode);
      for (int invocation = 0; invocation < 3; ++invocation) {
        auto image = torch::rand({1, 3, config.resolution, config.resolution},
                                 torch::TensorOptions().device(device))
                         .set_requires_grad(true);
        auto observed_image = independent_leaf(image);
        auto expected = eager.forward({image, {}}, false);
        auto actual = compiled.forward({observed_image, {}}, false);
        REQUIRE(actual.main.pred_logits.defined());
        REQUIRE(actual.main.pred_keypoints.has_value() == config.has_keypoints());
        REQUIRE(actual.enc_outputs.has_value() == (config.dec_layers > 0));
        if (config.dec_layers == 0)
          REQUIRE(actual.aux_outputs.empty());
        prediction_vjp(actual, expected, torch::kFloat32, false).backward();
        prediction_vjp(actual, expected, torch::kFloat32, true).backward();
        compare_tensor(observed_image.grad(), image.grad(), torch::kFloat32);
        const auto actual_parameters = compiled.named_parameters();
        for (const auto& parameter : eager.named_parameters()) {
          CAPTURE(parameter.key());
          const auto& observed = actual_parameters[parameter.key()];
          REQUIRE(observed.grad().defined() == parameter.value().grad().defined());
          if (observed.grad().defined())
            compare_tensor(observed.grad(), parameter.value().grad(), torch::kFloat32);
        }
        for (auto parameter : eager.parameters())
          parameter.mutable_grad() = torch::Tensor{};
        for (auto parameter : compiled.parameters())
          parameter.mutable_grad() = torch::Tensor{};
      }
      if (mode == rf::CompilationMode::kFullTrace)
        REQUIRE(Access::graph(compiled, true));
      if (mode == rf::CompilationMode::kSelective)
        REQUIRE(Access::backbone_identity(compiled, true));
      eager.eval();
      compiled.optimize_for_inference(1, false, mode);
      torch::NoGradGuard guard;
      const auto image = torch::rand({1, 3, config.resolution, config.resolution},
                                     torch::TensorOptions().device(device));
      for (int invocation = 0; invocation < 2; ++invocation) {
        const auto expected = eager.forward({image, {}}, false),
                   actual = compiled.forward({image, {}}, false);
        static_cast<void>(prediction_vjp(actual, expected, torch::kFloat32, true));
      }
    }
  }
}
