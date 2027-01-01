#include "training_fixture.h"
#if MMLTK_RFDETR_PYTHON_CHECKPOINT_LOADER
#include "checkpoint_fixture_support/upstream_oracle_fixture.h"
#endif
#include "backend/models/rfdetr/contract/preset_catalog.h"
#include "model_config_fixture.h"
#include "supervision/training_mask_loss.h"
#include "supervision/training_supervision.h"
#include "backend/ml/torch/tests/tensor_fixture.h"
#include "detection_ops.h"
#include "detection/detail/detection_sampling.h"
#include "detection/detail/detection_geometry.h"
#include "layers/detail/modules_technical.h"
#include "model.h"
#include "layers/detail/segmentation_depthwise.h"
#include "backend/ml/cuda/torch_autocast_scope.h"
#include "test_support/gpu/cuda_test_utils.hpp"
#include <ATen/Context.h>
#include <torch/nn/functional/vision.h>
#include <torch/nn/functional/conv.h>
#include <torch/nn/functional/normalization.h>
#include <torch/nn/functional/activation.h>
#include <torch/csrc/jit/frontend/tracer.h>
#include <torch/csrc/jit/runtime/graph_executor.h>
#include "compilation/traced_loss_cache.h"
#include "matching/matcher_workspace.h"
#include "matching/detr_matcher_cuda.h"
#include "runtime.h"
#include "keypoints/keypoint_ops.h"
#include "keypoints/keypoint_head.h"
#include "evaluation.h"
#include "common/system/execution_policy.h"
#include "common/system/numa_topology.h"
#include <limits>
#include <memory>
#include <array>
#include <cstdint>
#include <cstddef>
#include <string>
#include <vector>
#include <unordered_map>
#include <cmath>
using mmltk::backend::models::rfdetr::CriterionLayer;
using mmltk::backend::models::rfdetr::CriterionTerm;

namespace {
namespace ml_cuda = mmltk::backend::ml::cuda;
constexpr char kParityTags[] = "[rfdetr][parity]";
using mmltk::backend::ml::testsupport::independent_leaf;
namespace rf = mmltk::backend::models::rfdetr;
namespace tensor_fixture = mmltk::backend::ml::testsupport;
namespace F = torch::nn::functional;
using namespace torch::indexing;

// Literal independent equations from RF-DETR e9a138f70cc14e3fddca029a0683055e34ab8f35:
// utilities/box_ops.py, models/criterion.py and models/heads/segmentation.py.
// These fixtures use native full-precision matrix/convolution policy. They
// establish mathematical VJP equivalence, not upstream default-kernel bitwise
// identity, dataset-epoch identity, convergence or AP evidence.
torch::Tensor reference_mask_sample(const torch::Tensor& image, const torch::Tensor& points,
                                    bool nearest) {
  auto options = F::GridSampleFuncOptions().padding_mode(torch::kBorder).align_corners(false);
  if (nearest)
    options.mode(torch::kNearest);
  else
    options.mode(torch::kBilinear);
  return F::grid_sample(image, (2 * points - 1).unsqueeze(2), options).squeeze(3).squeeze(1);
}

torch::Tensor reference_corners(const torch::Tensor& boxes) {
  const auto coordinates = boxes.unbind(-1);
  const auto x = coordinates[0], y = coordinates[1], w = coordinates[2], h = coordinates[3];
  return torch::stack({x - 0.5 * w.clamp_min(0), y - 0.5 * h.clamp_min(0), x + 0.5 * w.clamp_min(0),
                       y + 0.5 * h.clamp_min(0)},
                      -1);
}

torch::Tensor reference_giou(const torch::Tensor& a, const torch::Tensor& b,
                             bool generalized = true, bool pairwise = false) {
  // CLEANUP-IGNORE: Independent upstream area oracle; sharing production promotion or arithmetic would hide defects.
  const auto box_area = [](const torch::Tensor& value) {
    // CLEANUP-IGNORE: This upstream numerical oracle independently verifies promotion and area arithmetic; sharing the production operation would make the parity check circular.
    const auto promoted =
        value.scalar_type() == torch::kFloat16 || value.scalar_type() == torch::kBFloat16
            ? value.to(torch::kFloat32)
            : value;
    return (promoted.select(-1, 2) - promoted.select(-1, 0)) *
           (promoted.select(-1, 3) - promoted.select(-1, 1));
  };
  const auto area_a = box_area(a), area_b = box_area(b);
  const auto span_area = [](const torch::Tensor& lower, const torch::Tensor& upper) {
    const auto wh = (upper - lower).clamp_min(0);
    return wh.select(-1, 0) * wh.select(-1, 1);
  };
  const auto left = [&](int64_t start) {
    return pairwise ? a.slice(-1, start, start + 2).unsqueeze(-2) : a.slice(-1, start, start + 2);
  };
  // CLEANUP-IGNORE: Intersection and enclosure reverse min/max; only the shared span-area arithmetic is factored.
  const auto right = [&](int64_t start) {
    return pairwise ? b.slice(-1, start, start + 2).unsqueeze(-3) : b.slice(-1, start, start + 2);
  };
  const auto intersection_lower = torch::maximum(left(0), right(0));
  const auto intersection_upper = torch::minimum(left(2), right(2));
  const auto intersection = span_area(intersection_lower, intersection_upper);
  const auto area =
      (pairwise ? area_a.unsqueeze(-1) + area_b.unsqueeze(-2) : area_a + area_b) - intersection;
  const auto iou = intersection / area.clamp_min(1e-7);
  if (!generalized)
    return iou;
  const auto enclosing_lower = torch::minimum(left(0), right(0));
  const auto enclosing_upper = torch::maximum(left(2), right(2));
  const auto enclosing = span_area(enclosing_lower, enclosing_upper);
  // CLEANUP-IGNORE: Independent GIoU oracle; sharing the production correction would hide mathematical defects.
  return iou - (enclosing - area) / enclosing.clamp_min(1e-7);
}

using rf::testsupport::one_image_targets;

void set_mask_layers(rf::ModelOutputs& outputs, bool sparse, const torch::Tensor& spatial,
                     const torch::Tensor& query, const torch::Tensor& bias) {
  if (sparse)
    outputs.main.sparse_pred_masks = rf::SparsePredMasks{spatial, query, bias};
  else
    outputs.main.pred_masks = spatial;
  outputs.aux_outputs = {outputs.main};
  outputs.enc_outputs = outputs.main;
}

std::pair<torch::Tensor, torch::Tensor> reference_mask_sums(const torch::Tensor& logits,
                                                            const torch::Tensor& labels) {
  const auto ce =
      (labels * torch::softplus(-logits) + (1 - labels) * torch::softplus(logits)).mean(1).sum();
  const auto probability = logits.sigmoid();
  const auto dice =
      (1 - (2 * (probability * labels).sum(1) + 1) / (probability.sum(1) + labels.sum(1) + 1))
          .sum();
  return {ce, dice};
}

void require_same_statistics(const rf::DetectionStatisticsPacket::Tensors& actual,
                             const rf::DetectionStatisticsPacket::Tensors& expected) {
  for (std::size_t field = 0; field < actual.size(); ++field) {
    CAPTURE(field);
    REQUIRE(torch::equal(actual[field], expected[field]));
  }
}

torch::Tensor matcher_target_boxes(const torch::TensorOptions& options) {
  return torch::tensor({{.3F, .4F, .2F, .2F}, {.75F, .72F, .17F, .21F}}, options);
}

torch::Tensor reference_depthwise(const torch::Tensor& input, const torch::Tensor& weight,
                                  const torch::Tensor& bias) {
  // Literal padded convolution, with its own ordinary autograd graph.
  std::vector<torch::Tensor> channels;
  for (int64_t channel = 0; channel < input.size(1); ++channel) {
    std::vector<torch::Tensor> rows;
    for (int64_t y = 0; y < input.size(2); ++y) {
      std::vector<torch::Tensor> cells;
      for (int64_t col = 0; col < input.size(3); ++col) {
        auto cell = bias.defined() ? bias[channel] : torch::zeros({}, input.options());
        for (int64_t ky = 0; ky < 3; ++ky)
          for (int64_t kx = 0; kx < 3; ++kx) {
            const auto iy = y + ky - 1, ix = col + kx - 1;
            if (iy >= 0 && iy < input.size(2) && ix >= 0 && ix < input.size(3))
              cell = cell + input.index({0, channel, iy, ix}) * weight.index({channel, 0, ky, kx});
          }
        cells.push_back(cell);
      }
      rows.push_back(torch::stack(cells));
    }
    channels.push_back(torch::stack(rows));
  }
  return torch::stack(channels).unsqueeze(0);
}

void require_stock_loss_vocabulary(const rf::CriterionResult& terms, std::size_t auxiliaries,
                                   bool encoder, bool masks) {
  const auto losses = rf::testsupport::oracle_criterion_tensors(terms);
  std::vector<std::string> suffixes{""};
  for (std::size_t layer = 0; layer < auxiliaries; ++layer)
    suffixes.push_back("_" + std::to_string(layer));
  if (encoder)
    suffixes.push_back("_enc");
  REQUIRE(losses.contains("class_error"));
  for (const auto& suffix : suffixes) {
    for (const auto key : {"loss_ce", "loss_bbox", "loss_giou", "cardinality_error"})
      REQUIRE(losses.contains(key + suffix));
    if (masks)
      for (const auto key : {"loss_mask_ce", "loss_mask_dice"})
        REQUIRE(losses.contains(key + suffix));
  }
  // Exhaust the upstream vocabulary: sufficient statistics never become map
  // entries, with or without a typed main-output consumer.
  REQUIRE(losses.size() == 1 + suffixes.size() * (masks ? 6 : 4));
}

// CLEANUP-IGNORE: Shared precision-loop headers introduce distinct area-gradient and epsilon-neighborhood bodies.
TEST_CASE("Stock geometry matches literal area promotion clamps and gradients", kParityTags) {
  tensor_fixture::FullMatrixPrecision precision;
  for (const auto device : tensor_fixture::available_devices())
    for (const auto dtype : {torch::kFloat16, torch::kBFloat16, torch::kFloat32, torch::kFloat64}) {
      CAPTURE(device, dtype);
      const auto options = torch::TensorOptions().device(device).dtype(dtype);
      auto boxes = torch::tensor({{0., 0., 0., 0.},
                                  {0., 0., 0.0002, 0.0002},
                                  {0., 0., -0.3, 0.2},
                                  {0.5, 0.5, 0.2, 0.4},
                                  {2., 2., 0.4, 0.2}},
                                 options)
                       .set_requires_grad(true);
      auto independent = independent_leaf(boxes);
      const auto target = torch::tensor({{0., 0., 0., 0.},
                                         {0., 0., 0.0002, 0.0002},
                                         {0., 0., 0., 0.2},
                                         {0.5, 0.5, 0.2, 0.4},
                                         {0., 0., 0.4, 0.2}},
                                        options);
      const auto actual = rf::aligned_generalized_box_iou(rf::box_cxcywh_to_xyxy(boxes),
                                                          rf::box_cxcywh_to_xyxy(target));
      const auto expected =
          reference_giou(reference_corners(independent), reference_corners(target));
      REQUIRE(torch::allclose(actual, expected, 1e-5, 1e-6));
      actual.sum().backward();
      expected.sum().backward();
      CAPTURE(boxes.grad(), independent.grad());
      REQUIRE(torch::allclose(boxes.grad(), independent.grad(), 1e-4, 1e-5, true));
      const auto pairwise = rf::pairwise_generalized_box_iou(reference_corners(boxes.detach()),
                                                             reference_corners(target));
      REQUIRE(torch::allclose(pairwise.diag(), expected.detach(), 1e-4, 1e-5));
    }
}

TEST_CASE("Stock categorical samples retain actual grid_sample half-pixel identities",
          kParityTags) {
  for (const auto device : tensor_fixture::available_devices())
    for (const int64_t width : {3, 16, 673}) {
      CAPTURE(device, width);
      auto mask = torch::arange(width, torch::kInt64)
                      .remainder(2)
                      .to(torch::kFloat32)
                      .view({1, 1, 1, width})
                      .to(device);
      auto bits = torch::zeros({1, (width + 63) / 64}, torch::kInt64);
      auto* words = reinterpret_cast<uint64_t*>(bits.data_ptr<int64_t>());
      for (int64_t x = 1; x < width; x += 2)
        words[x / 64] |= uint64_t{1} << (x % 64);
      std::vector<float> coordinates{-0.1f, 0.f, 1.f, 1.1f};
      for (int64_t x = 1; x < width; ++x) {
        const float tie = static_cast<float>(x) / static_cast<float>(width);
        coordinates.push_back(std::nextafter(tie, 0.f));
        coordinates.push_back(tie);
        coordinates.push_back(std::nextafter(tie, 1.f));
      }
      auto x = torch::tensor(coordinates, torch::kFloat32).to(device);
      auto points = torch::stack({x, torch::full_like(x, 0.5)}, -1).unsqueeze(0);
      rf::PackedTargetMasks packed{bits.to(device), 1, width};
      const auto actual = rf::sample_target_masks(
          packed, torch::zeros({1}, torch::TensorOptions().device(device).dtype(torch::kInt64)),
          points, "upstream categorical fixture");
      const auto expected = F::grid_sample(mask, (2 * points - 1).unsqueeze(2),
                                           F::GridSampleFuncOptions()
                                               .mode(torch::kNearest)
                                               .padding_mode(torch::kBorder)
                                               .align_corners(false))
                                .reshape_as(actual);
      CAPTURE(points.index({0, actual[0] != expected[0]}));
      REQUIRE(torch::equal(actual, expected));
    }
}

TEST_CASE("Projector SiLU retains the standard primitive and VJP through selective recording",
          "[rfdetr][parity][compilation]") {
  tensor_fixture::FullMatrixPrecision precision;
  for (const auto& [device, amp] : tensor_fixture::available_amp_precisions())
    for (const bool explicit_low_dtype : {false, true}) {
      if (explicit_low_dtype && amp == torch::kFloat32)
        continue;
      CAPTURE(device, amp, explicit_low_dtype);
      constexpr int64_t width = 9;
      const auto parameter_type = explicit_low_dtype ? amp : torch::kFloat32;
      auto module = rf::test_support::ProjectorConvTestAccess::make(width);
      module->to(device, parameter_type);
      const auto parameters = module->named_parameters();
      {
        torch::NoGradGuard guard;
        parameters["conv.weight"].copy_(
            torch::eye(width, parameters["conv.weight"].options()).view({width, width, 1, 1}));
        parameters["bn.weight"].fill_(0.5);
        parameters["bn.bias"].copy_(torch::tensor({-50., -12., -1., -1e-5, 0., 1e-5, 1., 12., 50.},
                                                  parameters["bn.bias"].options()));
      }
      rf::detail::SelectiveTensorRegion region("projector_silu_fixture");
      region.prepare(true, true, 1);
      for (int replay = 0; replay < 3; ++replay) {
        for (auto parameter : module->parameters())
          parameter.mutable_grad() = torch::Tensor{};
        auto input =
            (torch::arange(width * 6, torch::TensorOptions().device(device).dtype(parameter_type))
                     .reshape({1, width, 2, 3}) *
                 .031 +
             replay * .013)
                .set_requires_grad(true);
        auto reference_input = independent_leaf(input);
        auto weight = independent_leaf(parameters["conv.weight"]);
        auto norm_weight = independent_leaf(parameters["bn.weight"]);
        auto norm_bias = independent_leaf(parameters["bn.bias"]);
        torch::Tensor actual, expected, normalized;
        {
          ml_cuda::TorchAutocastScope scope(!explicit_low_dtype && amp != torch::kFloat32, amp);
          actual = region
                       .invoke(true, {input}, {module.get()},
                               [&](const auto& values) {
                                 return rf::detail::SelectiveTensorRegion::Tensors{
                                   rf::test_support::ProjectorConvTestAccess::invoke(
                                       *module, values.front())};
                               })
                       .front();
          auto convolved = F::conv2d(reference_input, weight).permute({0, 2, 3, 1});
          normalized =
              F::layer_norm(
                  convolved,
                  F::LayerNormFuncOptions({width}).weight(norm_weight).bias(norm_bias).eps(1e-6))
                  .permute({0, 3, 1, 2});
          expected = F::silu(normalized);
        }
        CAPTURE(actual.scalar_type(), normalized.scalar_type(), replay);
        REQUIRE(actual.scalar_type() == normalized.scalar_type());
        const auto incoming =
            torch::cos(torch::arange(actual.numel(), actual.options())).reshape_as(actual);
        actual.backward(incoming);
        expected.backward(incoming);
        const double tolerance = parameter_type == torch::kBFloat16 ? .04
                                 : amp == torch::kFloat32           ? 2e-5
                                                                    : .004;
        REQUIRE(torch::allclose(actual, expected, tolerance, tolerance));
        REQUIRE(torch::allclose(input.grad(), reference_input.grad(), tolerance, tolerance));
        REQUIRE(
            torch::allclose(parameters["conv.weight"].grad(), weight.grad(), tolerance, tolerance));
        REQUIRE(torch::allclose(parameters["bn.weight"].grad(), norm_weight.grad(), tolerance,
                                tolerance));
        REQUIRE(
            torch::allclose(parameters["bn.bias"].grad(), norm_bias.grad(), tolerance, tolerance));
      }
    }
}

TEST_CASE("Detector construction preserves pinned zero copy and DINO distribution invariants",
          kParityTags) {
  auto config = rf::test_support::small_first_preset_config();
  config.group_detr = 2;
  config.num_classes = 4;
  rf::NativeRfDetrModel model(config);
  const auto parameters = model.named_parameters();
  for (const auto& parameter : parameters) {
    const auto& name = parameter.key();
    const auto& value = parameter.value();
    if (name.starts_with("bbox_embed.layers.2.") ||
        (name.starts_with("transformer.enc_out_bbox_embed.") &&
         name.find(".layers.2.") != std::string::npos))
      CHECK(torch::count_nonzero(value).item<int64_t>() == 0);
    if (name.starts_with("backbone.0.encoder.encoder.")) {
      if (name.ends_with("bias") || name.ends_with("mask_token"))
        CHECK(torch::count_nonzero(value).item<int64_t>() == 0);
      if (value.dim() > 1 && !name.ends_with("mask_token")) {
        CAPTURE(name);
        CHECK(value.abs().max().item<float>() <= 2.F);
        CHECK(value.std().item<float>() > .015F);
        CHECK(value.std().item<float>() < .025F);
      }
    }
    if (name.starts_with("transformer.decoder.") &&
        (name.ends_with("sampling_offsets.weight") || name.ends_with("attention_weights.weight") ||
         name.ends_with("attention_weights.bias")))
      CHECK(torch::count_nonzero(value).item<int64_t>() == 0);
    if (name.starts_with("transformer.") && value.dim() > 1 &&
        name.find("enc_out_") == std::string::npos) {
      const auto bound =
          static_cast<float>(std::sqrt(6.0 / static_cast<double>(value.size(0) + value.size(1))));
      CHECK(value.abs().max().item<float>() <= bound);
    }
  }
  for (int group = 0; group < config.group_detr; ++group) {
    const auto prefix = "transformer.enc_out_";
    for (const auto& parameter : parameters)
      if (parameter.key().starts_with("class_embed.") ||
          parameter.key().starts_with("bbox_embed.")) {
        const auto separator = parameter.key().find('.');
        const auto group_name = prefix + parameter.key().substr(0, separator) + "." +
                                std::to_string(group) + parameter.key().substr(separator);
        REQUIRE(parameters.find(group_name) != nullptr);
        CHECK(torch::equal(parameters[group_name], parameter.value()));
        CHECK(parameters[group_name].data_ptr() != parameter.value().data_ptr());
      }
  }
  for (int layer = 1; layer < config.dec_layers; ++layer)
    for (const auto name : {"linear1.bias", "linear2.bias"})
      CHECK(torch::equal(
          parameters["transformer.decoder.layers." + std::to_string(layer) + "." + name],
          parameters["transformer.decoder.layers.0." + std::string(name)]));
  // Zero deltas preserve the selected encoder proposals, independent of top-k
  // order or random features. Decoder zero heads preserve their seeded boxes.
  torch::NoGradGuard guard;
  model.eval();
  const auto output = model.forward({torch::zeros({1, 3, 64, 64}), {}}, false);
  REQUIRE(output.enc_outputs);
  CHECK(torch::equal(output.main.pred_boxes, output.enc_outputs->pred_boxes));
  CHECK(torch::equal(output.enc_outputs->pred_boxes.slice(-1, 2, 4),
                     torch::full_like(output.enc_outputs->pred_boxes.slice(-1, 2, 4), .05)));
  auto centers = output.enc_outputs->pred_boxes.slice(-1, 0, 2) * 4.0 - .5;
  CHECK(torch::equal(centers, centers.round()));
}

TEST_CASE("Empty stock masks retain representation-specific connected expressions", kParityTags) {
  for (const bool sparse : {false, true})
    for (const bool nonfinite : {false, true}) {
      rf::ModelOutputs outputs;
      outputs.main.pred_logits =
          torch::tensor({{{0.3, -0.7}, {0.8, 0.2}}}, torch::kFloat32).set_requires_grad(true);
      outputs.main.pred_boxes = torch::ones({1, 2, 4}).set_requires_grad(true);
      auto spatial = torch::ones({1, 2, 2, 2});
      if (nonfinite)
        spatial.flatten()[5] = std::numeric_limits<float>::infinity();
      spatial.set_requires_grad(true);
      auto query = torch::ones({1, 2, 2}).set_requires_grad(true);
      auto bias = torch::zeros({1}).set_requires_grad(true);
      set_mask_layers(outputs, sparse, spatial, query, bias);
      rf::DetectionConfig config;
      config.num_classes = 2;
      config.group_detr = 1;
      config.include_masks = true;
      config.use_jit_traced_loss_ops = false;
      const auto empty = one_image_targets(torch::empty({0, 4}), torch::empty({0}, torch::kInt64));
      rf::DetectionStatisticsPacket::Tensors statistics;
      const auto losses = rf::detection_loss_terms(outputs, empty, config, true, 1.0, &statistics);
      require_stock_loss_vocabulary(losses, 1, true, true);
      REQUIRE(losses.at({CriterionTerm::classification}).item<float>() > 0.0F);
      // CLEANUP-IGNORE: Empty-target class error and zero matches differ from grouped foreground statistics.
      REQUIRE(losses.at({CriterionTerm::class_error}).item<float>() == 100.F);
      REQUIRE(
          rf::DetectionStatisticsPacket::get<^^rf::DetectionSufficientStatistics::matched_count>(
              statistics)
              .item<float>() == 0.F);
      // CLEANUP-IGNORE: These zero error and one-image facts inspect different reflected fields from mask matched counts.
      REQUIRE(
          rf::DetectionStatisticsPacket::get<^^rf::DetectionSufficientStatistics::class_error_sum>(
              statistics)
              .item<float>() == 0.F);
      REQUIRE(rf::DetectionStatisticsPacket::get<^^rf::DetectionSufficientStatistics::image_count>(
                  statistics)
                  .item<float>() == 1.F);
      for (const auto& statistic : statistics)
        REQUIRE_FALSE(statistic.requires_grad());
      for (const auto layer :
           {CriterionLayer{}, CriterionLayer::auxiliary(0), CriterionLayer::encoder()}) {
        const auto mask_loss = losses.at({CriterionTerm::mask_ce, layer}) +
                               losses.at({CriterionTerm::mask_dice, layer});
        REQUIRE(mask_loss.requires_grad());
        if (sparse && nonfinite)
          REQUIRE(torch::isnan(mask_loss).all().item<bool>());
        else
          REQUIRE(mask_loss.item<float>() == 0.0F);
      }
      losses.at({CriterionTerm::mask_ce}).backward();
      REQUIRE(spatial.grad().defined());
      REQUIRE(spatial.grad().count_nonzero().item<int64_t>() == 0);
      if (sparse) {
        REQUIRE(query.grad().defined());
        REQUIRE(bias.grad().defined());
      }
    }
}

TEST_CASE("Depthwise VJP uses original weight precision outside forward autocast", kParityTags) {
  tensor_fixture::FullMatrixPrecision precision;
  for (const auto& [device, amp] : tensor_fixture::available_amp_precisions()) {
    const auto options = torch::TensorOptions().device(device).dtype(torch::kFloat32);
    auto input =
        (torch::arange(18, options).reshape({1, 2, 3, 3}) * 0.07137 - 0.3).set_requires_grad(true);
    auto weight =
        (torch::arange(18, options).reshape({2, 1, 3, 3}) * 0.02317 - 0.1).set_requires_grad(true);
    auto bias = torch::tensor({0.03713, -0.06217}, options).set_requires_grad(true);
    torch::Tensor output;
    {
      ml_cuda::TorchAutocastScope scope(amp != torch::kFloat32, amp);
      output = rf::segmentation_depthwise(input, weight, bias);
    }
    auto incoming =
        (torch::arange(18, options).reshape_as(output) * 0.04113 + 0.037).to(output.scalar_type());
    output.backward(incoming);
    // Independent literal convolution, differentiated in original FP32. This
    // bypasses native custom backward and avoids an im2col reference expansion.
    auto x = independent_leaf(input), w = independent_leaf(weight), b = independent_leaf(bias);
    const auto reference = reference_depthwise(x, w, b);
    reference.backward(incoming.to(torch::kFloat32));
    tensor_fixture::require_gradients_close({{input, x}, {weight, w}, {bias, b}}, 1e-5, 1e-6);
  }
}

TEST_CASE("Depthwise dispatcher replay keeps original-weight VJPs and optional gradients",
          "[rfdetr][parity][compilation]") {
  tensor_fixture::FullMatrixPrecision precision;
  for (const auto& [device, amp] : tensor_fixture::available_amp_precisions())
    for (const bool has_bias : {false, true})
      for (const bool train_weight : {false, true}) {
        CAPTURE(device, amp, has_bias, train_weight);
        const auto options = torch::TensorOptions().device(device).dtype(torch::kFloat32);
        const auto make_input = [&](int replay) {
          return (torch::arange(18, options).reshape({1, 2, 3, 3}) * .07137 - .3 + replay * .0123)
              .set_requires_grad(true);
        };
        auto input = make_input(0);
        auto weight = (torch::arange(18, options).reshape({2, 1, 3, 3}) * .02317 - .1)
                          .set_requires_grad(train_weight);
        auto bias = has_bias ? torch::tensor({.03713, -.06217}, options).set_requires_grad(true)
                             : torch::Tensor{};
        const auto arguments = [&](const torch::Tensor& x) {
          torch::jit::Stack args{x, weight};
          if (has_bias)
            args.emplace_back(bias);
          return args;
        };
        std::shared_ptr<torch::jit::Graph> graph;
        torch::Tensor output;
        {
          ml_cuda::TorchAutocastScope scope(amp != torch::kFloat32, amp);
          auto trace = torch::jit::tracer::trace(
              arguments(input),
              [](torch::jit::Stack args) {
                return torch::jit::Stack{rf::segmentation_depthwise(
                    args[0].toTensor(), args[1].toTensor(),
                    args.size() == 3 ? args[2].toTensor() : torch::Tensor{})};
              },
              [](const torch::autograd::Variable&) { return std::string{}; }, false, false);
          graph = trace.first->graph;
          output = trace.second[0].toTensor();
        }
        REQUIRE(graph->toString().contains("mmltk::segmentation_depthwise"));
        REQUIRE_FALSE(graph->toString().contains("aten::conv2d"));
        torch::jit::GraphExecutor executor(graph, "depthwise_dispatch");
        for (int replay = 0; replay <= 4; ++replay) {
          CAPTURE(replay);
          if (replay) {
            input = make_input(replay);
            {
              torch::NoGradGuard guard;
              weight.add_(.00317);  // Live weight values cannot become capture constants.
            }
            // Replay precision belongs to the opaque node, independently of ambient
            // autocast (the production recorded-graph executor excludes that key).
            ml_cuda::TorchAutocastScope scope(false, amp);
            auto stack = arguments(input);
            executor.run(stack);
            output = stack[0].toTensor();
          }
          {
            ml_cuda::TorchAutocastScope scope(amp != torch::kFloat32, amp);
            const auto eager =
                F::conv2d(input, weight, F::Conv2dFuncOptions().bias(bias).padding(1).groups(2));
            REQUIRE(output.scalar_type() == eager.scalar_type());
            REQUIRE(torch::allclose(output, eager, 1e-5, 1e-6));
          }
          auto x = independent_leaf(input), w = independent_leaf(weight, train_weight);
          auto b = has_bias ? independent_leaf(bias) : torch::Tensor{};
          const auto expected = reference_depthwise(x, w, b);
          std::vector<torch::Tensor> native_inputs{input}, reference_inputs{x};
          if (train_weight) {
            native_inputs.push_back(weight);
            reference_inputs.push_back(w);
          }
          if (has_bias) {
            native_inputs.push_back(bias);
            reference_inputs.push_back(b);
          }
          const auto incoming = (torch::arange(18, options).reshape_as(output) * .04113 + .037)
                                    .to(output.scalar_type());
          for (const double scale : {1., .75}) {
            const auto cotangent = incoming * scale;
            const auto actual_grads =
                torch::autograd::grad({output}, native_inputs, {cotangent}, true);
            const auto expected_grads = torch::autograd::grad(
                {expected}, reference_inputs, {cotangent.to(torch::kFloat32)}, true);
            for (size_t i = 0; i < native_inputs.size(); ++i)
              REQUIRE(torch::allclose(actual_grads[i], expected_grads[i], 1e-5, 1e-6));
          }
          REQUIRE_FALSE(weight.grad().defined());
        }
      }
}

TEST_CASE("IA-BCE casts detached quality independently into mixed precision destinations",
          "[rfdetr][parity][compilation]") {
  rf::testsupport::MatcherExecutionFixture fixture;
  rf::ScopedRuntimeContext runtime(nullptr, 0, &fixture.workspace);
  // CLEANUP-IGNORE: Precision and trace loop headers precede unrelated quality-cast and exceptional matcher bodies.
  for (const auto& [device, amp] : tensor_fixture::available_amp_precisions())
    for (const bool traced : {false, true}) {
      CAPTURE(device, amp, traced);
      const auto options = torch::TensorOptions().device(device).dtype(torch::kFloat32);
      rf::DetectionConfig config;
      config.num_classes = 2;
      config.group_detr = 1;
      config.ia_bce_loss = true;
      config.use_jit_traced_loss_ops = traced;
      config.set_cost_bbox = 100;
      const auto box = torch::tensor({{.3F, .4F, .2F, .2F}}, options);
      const auto gt = one_image_targets(box, torch::zeros({1}, options.dtype(torch::kInt64)));
      for (int replay = 0; replay < 4; ++replay) {
        CAPTURE(replay);
        auto logits = (torch::tensor({{{0.F, -.7F}, {.37F, .81F}}}, options) + replay * .071)
                          .to(amp)
                          .set_requires_grad(true);
        auto reference_logits = independent_leaf(logits);
        rf::ModelOutputs outputs;
        outputs.main.pred_logits = logits;
        // CLEANUP-IGNORE: The following autocast scope invokes matching, unlike the separately tested depthwise convolution.
        outputs.main.pred_boxes =
            torch::tensor({{{.33F, .42F, .2F, .2F}, {.8F, .8F, .1F, .1F}}}, options)
                .set_requires_grad(true);
        torch::Tensor actual, expected;
        {
          ml_cuda::TorchAutocastScope scope(amp != torch::kFloat32, amp);
          // CLEANUP-IGNORE: Different AMP parity cases explicitly assert their expected native assignment before distinct independent numerical comparisons.
          const auto indices = rf::matcher_indices(outputs, gt, config, true);
          REQUIRE(indices[0].first.item<int64_t>() == 0);
          actual = rf::detection_loss_terms(outputs, gt, config, true, 1.)
                       .at({CriterionTerm::classification});
          const auto probability = reference_logits.sigmoid();
          const auto iou =
              reference_giou(reference_corners(outputs.main.pred_boxes[0][0].detach().unsqueeze(0)),
                             reference_corners(box), false)
                  .squeeze(0);
          const auto quality = (torch::pow(probability[0][0][0], config.focal_alpha) *
                                torch::pow(iou, 1 - config.focal_alpha))
                                   .clamp_min(.01)
                                   .detach();
          auto positive = torch::zeros_like(reference_logits);
          auto negative =
              torch::pow(probability, 2.);  // pow's autocast policy is part of this boundary.
          REQUIRE(negative.scalar_type() == torch::kFloat32);
          positive.index_put_({0, 0, 0}, quality.to(positive.scalar_type()));
          const auto negative_quality = 1 - quality.to(negative.scalar_type());
          negative.index_put_({0, 0, 0}, negative_quality);
          expected = (negative * reference_logits -
                      F::logsigmoid(reference_logits) * (positive + negative))
                         .sum();
          if (amp != torch::kFloat32 && replay == 0) {
            const auto rounded =
                (1 - quality.to(positive.scalar_type())).to(negative.scalar_type());
            REQUIRE_FALSE(torch::equal(negative_quality, rounded));
          }
        }
        const double tolerance = !traced || amp == torch::kFloat32 ? 1e-6
                                 : amp == torch::kFloat16          ? 1e-3
                                                                   : 8e-3;
        REQUIRE(torch::allclose(actual, expected, tolerance, tolerance));
        const auto expected_grad = torch::autograd::grad({expected}, {reference_logits})[0];
        for (int retained = 0; retained < 2; ++retained) {
          const auto actual_grad = torch::autograd::grad({actual}, {logits}, {}, true)[0];
          REQUIRE(torch::allclose(actual_grad, expected_grad, tolerance, tolerance));
        }
        REQUIRE_FALSE(outputs.main.pred_boxes.grad().defined());
      }
    }
}

TEST_CASE("Compact detection terms match independent FP32 costs for low-dtype predictions",
          kParityTags) {
  MMLTK_SKIP_IF_NO_CUDA("CUDA unavailable; compact FP32 detection costs remain unverified");
  for (const auto& [device, dtype] : tensor_fixture::available_amp_precisions()) {
    if (!device.is_cuda())
      continue;
    const auto options = torch::TensorOptions().device(device).dtype(torch::kFloat32);
    const auto logits =
        torch::tensor({{{.37F, -.71F}, {8.F, -9.F}, {-1.3F, 2.1F}}}, options.dtype(dtype));
    // CLEANUP-IGNORE: Three single-image queries are different fixture data from the four two-image exceptional queries.
    const auto boxes =
        torch::tensor({{{.31F, .42F, .21F, .19F}, {.8F, .7F, .1F, .2F}, {.55F, .33F, .25F, .15F}}},
                      options.dtype(dtype));
    const auto target = matcher_target_boxes(options);
    const auto labels = torch::tensor({0, 1}, options.dtype(torch::kInt64));
    const auto zero = torch::zeros({1}, options.dtype(torch::kInt64)),
               count = torch::full({1}, 2, options.dtype(torch::kInt64));
    ml_cuda::TorchAutocastScope amp(dtype != torch::kFloat32, dtype);
    std::array<torch::Tensor, 3> expected;
    {
      ml_cuda::TorchAutocastScope fp32(false, torch::kFloat32);
      const auto z = logits[0].to(torch::kFloat32), p = z.sigmoid(),
                 b = boxes[0].to(torch::kFloat32);
      expected[0] =
          .25 * (1 - p).square() * torch::softplus(-z) - .75 * p.square() * torch::softplus(z);
      expected[1] = (b.unsqueeze(1) - target.unsqueeze(0)).abs().sum(-1);
      expected[2] = -reference_giou(reference_corners(b), reference_corners(target), true, true);
    }
    for (int term = 0; term < 3; ++term) {
      CAPTURE(dtype, term);
      auto actual = torch::empty({6}, options);
      rf::pairwise_detection_cost_cuda_out(actual, logits, boxes, labels, target, zero, count, zero,
                                           3, 2, term == 0 ? 1 : 0, term == 1 ? 1 : 0,
                                           term == 2 ? 1 : 0, .25);
      REQUIRE(torch::allclose(actual.view({3, 2}), expected[term], 1e-5, 1e-6));
    }
  }
}

TEST_CASE("Exceptional AMP matching reconstructs full-domain FP32 mask and detection costs",
          kParityTags) {
  MMLTK_SKIP_IF_NO_CUDA(
      "CUDA unavailable; FP32 exceptional matcher reconstruction remains unverified");
  rf::testsupport::MatcherExecutionFixture fixture;
  rf::ScopedRuntimeContext runtime(nullptr, 0, &fixture.workspace);
  tensor_fixture::FullMatrixPrecision precision;
  for (const auto& [device, dtype] : tensor_fixture::available_amp_precisions()) {
    if (!device.is_cuda())
      continue;
    for (const bool sparse : {false, true})
      for (const bool traced : {false, true}) {
        CAPTURE(dtype, sparse, traced);
        const auto options = torch::TensorOptions().device(device).dtype(torch::kFloat32);
        rf::ModelOutputs outputs;
        outputs.main.pred_logits =
            torch::tensor({{{std::numeric_limits<float>::quiet_NaN()}, {8.F}}, {{0.F}, {-3.F}}},
                          options.dtype(dtype));
        outputs.main.pred_boxes =
            torch::tensor({{{.31F, .42F, .21F, .19F}, {.8F, .7F, .1F, .2F}},
                           {{.55F, .33F, .25F, .15F}, {.25F, .73F, .15F, .27F}}},
                          options.dtype(dtype));
        const auto mask_logits = torch::tensor({20.F, -20.F, 12.F, -7.F}, options.dtype(dtype))
                                     .view({2, 2, 1, 1})
                                     .expand({2, 2, 64, 64})
                                     .contiguous();
        if (sparse)
          outputs.main.sparse_pred_masks = rf::SparsePredMasks{
            mask_logits, torch::eye(2, options.dtype(dtype)).unsqueeze(0).expand({2, 2, 2}),
            torch::zeros({1}, options)};
        else
          outputs.main.pred_masks = mask_logits;
        rf::PreparedTargets gt;
        gt.all_boxes = matcher_target_boxes(options);
        gt.all_labels = torch::zeros({2}, options.dtype(torch::kInt64));
        gt.offsets = {0, 1};
        gt.counts = {1, 1};
        gt.batch_size = 2;
        auto bits = torch::full({2, 64}, int64_t{-1}, options.dtype(torch::kInt64));
        bits[0].zero_();
        gt.packed_masks = rf::PackedTargetMasks{bits, 64, 64};
        rf::LayerMaskSamples samples;
        samples.matcher = torch::full({1, 4096, 2}, .5, options);
        rf::DetectionConfig config;
        config.num_classes = 1;
        config.group_detr = 1;
        config.include_masks = true;
        config.mask_point_sample_ratio = 1;
        config.set_cost_class = 2;
        config.set_cost_bbox = 5;
        config.set_cost_giou = 2;
        config.mask_ce_loss_coef = 1;
        config.mask_dice_loss_coef = 1;
        config.use_jit_traced_loss_ops = traced;
        // An independent full BQ-by-sum(T) CPU oracle includes cross-image pairs
        // when selecting the exceptional replacement, just like the contract.
        const auto z = outputs.main.pred_logits.flatten(0, 1).cpu().to(torch::kFloat32),
                   p = z.sigmoid();
        const auto b = outputs.main.pred_boxes.flatten(0, 1).cpu().to(torch::kFloat32),
                   t = gt.all_boxes.cpu();
        auto cost = 2 * (.25 * (1 - p).square() * torch::softplus(-z) -
                         .75 * p.square() * torch::softplus(z))
                            .expand({4, 2}) +
                    5 * (b.unsqueeze(1) - t.unsqueeze(0)).abs().sum(-1) -
                    2 * reference_giou(reference_corners(b), reference_corners(t), true, true);
        const auto m = torch::tensor({20.F, -20.F, 12.F, -7.F}).unsqueeze(1),
                   truth = torch::tensor({0.F, 1.F}).unsqueeze(0), probability = m.sigmoid();
        cost += torch::softplus(-m) * truth + torch::softplus(m) * (1 - truth) + 1 -
                (2 * 4096 * probability * truth + 1) / (4096 * probability + 4096 * truth + 1);
        const auto finite = torch::isfinite(cost), finite_values = cost.index({finite});
        const auto sentinel = finite_values.max() + finite_values.abs().max() + 1;
        cost = torch::where(finite, cost, sentinel);
        ml_cuda::TorchAutocastScope amp(dtype != torch::kFloat32, dtype);
        const auto pairs = rf::matcher_indices(outputs, gt, config, true, samples);
        for (int image = 0; image < 2; ++image) {
          const auto expected = cost.narrow(0, image * 2, 2).narrow(1, image, 1);
          REQUIRE(torch::allclose(fixture.workspace.cpu_matrix(0, image), expected, 1e-5, 1e-5));
          REQUIRE(pairs[image].first.item<int64_t>() == expected.argmin().item<int64_t>());
        }
      }
  }
}

TEST_CASE("Matcher FP32 policy retains the upstream AMP assignment difference", kParityTags) {
  rf::testsupport::MatcherExecutionFixture fixture;
  rf::ScopedRuntimeContext runtime(nullptr, 0, &fixture.workspace);
  for (const auto device : tensor_fixture::available_devices()) {
    const auto options = torch::TensorOptions().device(device).dtype(torch::kFloat32);
    rf::ModelOutputs outputs;
    outputs.main.pred_logits = torch::tensor({{{0.F}, {8.F}}}, options.dtype(torch::kBFloat16));
    outputs.main.pred_boxes =
        torch::tensor({{{.1F, .1F, .05F, .05F}, {.88375F, .88375F, .05F, .05F}}}, options);
    const auto gt = one_image_targets(outputs.main.pred_boxes[0].narrow(0, 0, 1),
                                      torch::zeros({1}, options.dtype(torch::kInt64)));
    rf::DetectionConfig config;
    config.num_classes = 1;
    config.group_detr = 1;
    config.set_cost_class = 2;
    config.set_cost_bbox = 5;
    config.set_cost_giou = 2;
    config.use_jit_traced_loss_ops = false;
    // CLEANUP-IGNORE: Fixed BF16 matching policy differs from the varying-dtype IA-BCE destination case.
    ml_cuda::TorchAutocastScope amp(device.is_cuda(), torch::kBFloat16);
    // CLEANUP-IGNORE: Different AMP parity cases explicitly assert their expected native assignment before distinct independent numerical comparisons.
    const auto assignment = rf::matcher_indices(outputs, gt, config, true);
    REQUIRE(assignment[0].first.item<int64_t>() == 0);
    if (!device.is_cuda())
      continue;
    const auto z = outputs.main.pred_logits[0], p = z.sigmoid();
    // Untouched upstream arithmetic deliberately retains rounded BF16 sigmoid
    // and log_sigmoid results, followed by autocast's FP32 pow operations.
    const auto class_cost = .25 * torch::pow(1 - p, 2.) * -F::logsigmoid(z) -
                            .75 * torch::pow(p, 2.) * -F::logsigmoid(-z);
    const auto l1 = (outputs.main.pred_boxes[0] - gt.all_boxes).abs().sum(-1);
    const auto giou = reference_giou(reference_corners(outputs.main.pred_boxes[0]),
                                     reference_corners(gt.all_boxes.expand({2, 4})));
    const auto upstream = 2 * class_cost.squeeze(-1) + 5 * l1 - 2 * giou;
    REQUIRE(upstream.argmin().item<int64_t>() == 1);
  }
}

TEST_CASE("Encoder mask projection follows learned upstream skip-block equations", kParityTags) {
  tensor_fixture::FullMatrixPrecision precision;
  for (const bool selective : {false, true})
    for (const auto device : tensor_fixture::available_devices()) {
      rf::SegmentationHead head(2, 1, 1, 1);
      head->to(device);
      head->prepare_selective(true, selective, 1);
      tensor_fixture::affine_parameters(*head, 0.0317, -0.17);
      auto spatial =
          torch::tensor({{{{0.2, -0.4}, {0.7, 0.1}}, {{-0.3, 0.9}, {0.4, -0.8}}}}, torch::kFloat32)
              .to(device)
              .set_requires_grad(true);
      auto query = torch::tensor({{{0.17, -0.39}, {0.71, 0.23}, {-0.47, 0.83}}}, torch::kFloat32)
                       .to(device)
                       .set_requires_grad(true);
      auto native = head->forward(spatial, {query}, {2, 2}, true).front();
      auto weights = tensor_fixture::independent_parameters(*head);
      auto x = independent_leaf(spatial), q = independent_leaf(query);
      const auto linear = [&](const torch::Tensor& input, const std::string& name) {
        return torch::matmul(input, weights.at(name + ".weight").transpose(0, 1)) +
               weights.at(name + ".bias");
      };
      const auto mean = q.mean(-1, true);
      auto normalized = (q - mean) / torch::sqrt((q - mean).square().mean(-1, true) + 1e-5);
      normalized = normalized * weights.at("query_features_block.norm_in.weight") +
                   weights.at("query_features_block.norm_in.bias");
      auto hidden = linear(normalized, "query_features_block.layers.0");
      hidden = 0.5 * hidden * (1 + torch::erf(hidden / std::sqrt(2.0)));
      const auto projected_query =
          linear(q + linear(hidden, "query_features_block.layers.2"), "query_features_proj");
      const auto projected_spatial =
          torch::matmul(weights.at("spatial_features_proj.weight").reshape({2, 2}), x.flatten(2)) +
          weights.at("spatial_features_proj.bias").reshape({1, 2, 1});
      const auto expected =
          (torch::bmm(projected_query, projected_spatial) + weights.at("bias")).reshape_as(native);
      REQUIRE(torch::allclose(native, expected, 1e-5, 1e-6));
      const auto sparse = head->sparse_forward(spatial, {query}, {2, 2}, true).front();
      REQUIRE(torch::allclose(sparse.spatial_features.flatten(2), projected_spatial, 1e-5, 1e-6));
      // CLEANUP-IGNORE: Shared backward/comparison helpers operate on mask features here and encoder proposals in the other case.
      REQUIRE(torch::allclose(sparse.query_features, projected_query, 1e-5, 1e-6));
      tensor_fixture::backward_squared({native, expected});
      tensor_fixture::require_gradients_close({{spatial, x}, {query, q}}, 1e-5, 1e-6);
      for (const auto& parameter : head->named_parameters()) {
        // CLEANUP-IGNORE: Excluded learned blocks differ from a dynamically undefined reference gradient in decoder-tail coverage.
        if (parameter.key().starts_with("blocks.")) {
          REQUIRE_FALSE(parameter.value().grad().defined());
          continue;
        }
        REQUIRE(parameter.value().grad().defined());
        // CLEANUP-IGNORE: An isolated gradient assertion follows block-specific admission; it does not duplicate the full MLP loop.
        REQUIRE(torch::allclose(parameter.value().grad(), weights.at(parameter.key()).grad(), 1e-5,
                                1e-6));
      }
    }
}

TEST_CASE("Stock matched classification and box losses follow independent grouped equations",
          kParityTags) {
  rf::testsupport::MatcherExecutionFixture fixture;
  rf::ScopedRuntimeContext runtime(nullptr, 0, &fixture.workspace);
  tensor_fixture::FullMatrixPrecision precision;
  for (const auto device : tensor_fixture::available_devices())
    for (const bool ia : {false, true})
      for (const int groups : {1, 2}) {
        rf::DetectionConfig config;
        config.num_classes = 2;
        config.group_detr = groups;
        config.ia_bce_loss = ia;
        config.include_masks = false;
        config.aux_loss = false;
        config.two_stage = false;
        config.use_jit_traced_loss_ops = false;
        config.set_cost_class = 2;
        config.set_cost_bbox = 5;
        config.set_cost_giou = 2;
        config.cls_loss_coef = 1.3;
        config.bbox_loss_coef = 4.1;
        config.giou_loss_coef = 2.7;
        rf::populate_default_detection_weights(config);
        auto logits = torch::tensor({{{1.1, -0.4}, {-0.7, 0.8}}}, torch::kFloat32)
                          .repeat({1, groups, 1})
                          .to(device)
                          .set_requires_grad(true);
        auto boxes =
            torch::tensor({{{0.31, 0.42, 0.21, 0.19}, {0.8, 0.7, 0.1, 0.2}}}, torch::kFloat32)
                .repeat({1, groups, 1})
                .to(device)
                .set_requires_grad(true);
        const auto gt_box = torch::tensor({{0.3, 0.4, 0.2, 0.2}}, torch::kFloat32).to(device);
        const auto gt = one_image_targets(
            gt_box, torch::zeros({1}, torch::TensorOptions().device(device).dtype(torch::kInt64)));
        rf::ModelOutputs output;
        output.main.pred_logits = logits;
        output.main.pred_boxes = boxes;
        const auto pairs = rf::matcher_indices(output, gt, config, true);
        REQUIRE(torch::equal(pairs[0].first, torch::arange(0, groups * 2, 2, torch::kInt64)));
        rf::DetectionStatisticsPacket::Tensors statistics;
        const auto losses = rf::detection_loss_terms(
            output, gt, config, true, torch::tensor(double(groups), boxes.options()), &statistics);
        require_stock_loss_vocabulary(losses, 0, false, false);
        auto l = independent_leaf(logits), b = independent_leaf(boxes);
        const auto selected = torch::arange(
            0, groups * 2, 2, torch::TensorOptions().device(device).dtype(torch::kInt64));
        const auto selected_boxes = b[0].index_select(0, selected);
        const auto corners = reference_corners(selected_boxes),
                   gt_corners = reference_corners(gt_box.expand_as(selected_boxes));
        const auto giou = reference_giou(corners, gt_corners);
        const auto l1 = (selected_boxes - gt_box).abs().sum() / groups;
        const auto box_loss = (1 - giou).sum() / groups;
        const auto probability = l.sigmoid();
        auto labels = torch::zeros_like(l);
        labels.index_put_({0, selected, 0}, 1.0);
        torch::Tensor classification;
        if (ia) {
          // Positive quality uses IoU, not generalized IoU. Derive area independently.
          const auto wh = (torch::minimum(corners.slice(-1, 2, 4), gt_corners.slice(-1, 2, 4)) -
                           torch::maximum(corners.slice(-1, 0, 2), gt_corners.slice(-1, 0, 2)))
                              .clamp_min(0);
          const auto inter = wh.select(-1, 0) * wh.select(-1, 1);
          const auto iou =
              inter / (selected_boxes.select(-1, 2) * selected_boxes.select(-1, 3) + 0.04 - inter)
                          .clamp_min(1e-7);
          const auto quality = (probability.index({0, selected, 0}).pow(config.focal_alpha) *
                                iou.detach().pow(1 - config.focal_alpha))
                                   .clamp_min(0.01)
                                   .detach();
          auto positive = torch::zeros_like(l);
          positive.index_put_({0, selected, 0}, quality);
          auto negative = probability.square();
          negative.index_put_({0, selected, 0}, 1 - quality);
          classification =
              (positive * torch::softplus(-l) + negative * torch::softplus(l)).sum() / groups;
        } else {
          const auto probability_target = probability * labels + (1 - probability) * (1 - labels);
          classification = ((labels * torch::softplus(-l) + (1 - labels) * torch::softplus(l)) *
                            (1 - probability_target).square() *
                            (config.focal_alpha * labels + (1 - config.focal_alpha) * (1 - labels)))
                               .sum() /
                           groups;
        }
        REQUIRE(
            rf::DetectionStatisticsPacket::get<^^rf::DetectionSufficientStatistics::matched_count>(
                statistics)
                .item<float>() == static_cast<float>(groups));
        // CLEANUP-IGNORE: Reflected class-error/image/cardinality facts differ from the mask fixture's matched-count facts.
        REQUIRE(rf::DetectionStatisticsPacket::get<
                    ^^rf::DetectionSufficientStatistics::class_error_sum>(statistics)
                    .item<float>() == 0.F);
        REQUIRE(
            rf::DetectionStatisticsPacket::get<^^rf::DetectionSufficientStatistics::image_count>(
                statistics)
                .item<float>() == 1.F);
        REQUIRE(rf::DetectionStatisticsPacket::get<
                    ^^rf::DetectionSufficientStatistics::cardinality_error_sum>(statistics)
                    .item<float>() == static_cast<float>(2 * groups - 1));
        for (const auto& statistic : statistics)
          REQUIRE_FALSE(statistic.requires_grad());
        REQUIRE(torch::allclose(losses.at({CriterionTerm::classification}), classification, 1e-5,
                                1e-6));
        REQUIRE(torch::allclose(losses.at({CriterionTerm::l1}), l1, 1e-5, 1e-6));
        REQUIRE(torch::allclose(losses.at({CriterionTerm::giou}), box_loss, 1e-5, 1e-6));
        auto distributed_config = config;
        distributed_config.world_size = 2;
        int reductions = 0;
        rf::DetectionStatisticsPacket::Tensors distributed_statistics;
        const auto distributed = rf::detection_loss_terms(
            output, gt, distributed_config, true, true,
            [&](torch::Tensor& count) {
              ++reductions;
              count.add_(3 * groups);
            },
            &distributed_statistics);
        REQUIRE(reductions == 1);
        require_same_statistics(statistics, distributed_statistics);
        REQUIRE(torch::allclose(distributed.at({CriterionTerm::classification}), classification / 4,
                                1e-5, 1e-6));
        REQUIRE(torch::allclose(distributed.at({CriterionTerm::l1}), l1 / 4, 1e-5, 1e-6));
        auto summed_config = config;
        summed_config.sum_group_losses = true;
        const auto summed = rf::detection_loss_terms(output, gt, summed_config, true, false);
        require_stock_loss_vocabulary(summed, 0, false, false);
        REQUIRE(torch::allclose(summed.at({CriterionTerm::classification}), classification * groups,
                                1e-5, 1e-6));
        auto layered = output;
        auto background = output.main;
        background.pred_logits = torch::full_like(logits, -2);
        layered.aux_outputs = {background};
        layered.enc_outputs = background;
        rf::DetectionStatisticsPacket::Tensors main_statistics;
        const auto layered_losses =
            rf::detection_loss_terms(layered, gt, config, true, 1.0, &main_statistics);
        require_stock_loss_vocabulary(layered_losses, 1, true, false);
        REQUIRE(layered_losses.at({CriterionTerm::cardinality_error, CriterionLayer::auxiliary(0)})
                    .item<float>() == 1.F);
        REQUIRE(layered_losses.at({CriterionTerm::cardinality_error, CriterionLayer::encoder()})
                    .item<float>() == 1.F);
        require_same_statistics(statistics, main_statistics);
        const auto actual = rf::weighted_detection_loss(losses, config, device);
        const auto expected = 1.3 * classification + 4.1 * l1 + 2.7 * box_loss;
        actual.backward();
        expected.backward();
        tensor_fixture::require_gradients_close({{logits, l}, {boxes, b}}, 1e-5, 1e-6);
      }
}

TEST_CASE("Stock dense and sparse masks share explicit CPU CUDA samples and retained trace VJPs",
          kParityTags) {
  tensor_fixture::FullMatrixPrecision precision;
  rf::testsupport::MatcherExecutionFixture fixture;
  auto& workspace = fixture.workspace;
  rf::ScopedRuntimeContext runtime(nullptr, 0, &workspace);
  for (const auto device : tensor_fixture::available_devices())
    for (bool sparse : {false, true})
      for (int change : {0, 1, 2, 3, 4, 5, 6}) {
        CAPTURE(device, sparse, change);
        const auto prior_identity = workspace.loss_cache().sigmoid_focal.identity();
        const auto amp = change == 1 || change == 3 ? torch::kFloat16
                         : change == 2              ? torch::kBFloat16
                                                    : torch::kFloat32;
        const int64_t ratio = change == 1 ? 4 : 2;
        const double alpha = change == 3 ? 0.6 : 0.25, denominator = change == 5 ? 3.0 : 1.0;
        rf::DetectionConfig config;
        config.num_classes = 2;
        config.group_detr = 1;
        config.include_masks = true;
        config.ia_bce_loss = false;
        config.mask_point_sample_ratio = ratio;
        config.focal_alpha = alpha;
        for (const auto layer :
             {CriterionLayer{}, CriterionLayer::auxiliary(0), CriterionLayer::encoder()}) {
          config.weights.push_back({{CriterionTerm::classification, layer}, 1.3});
          config.weights.push_back({{CriterionTerm::mask_ce, layer}, 2.1});
          config.weights.push_back({{CriterionTerm::mask_dice, layer}, 0.7});
        }
        const auto options = torch::TensorOptions().dtype(torch::kFloat32).device(device);
        auto gt = one_image_targets(torch::tensor({{0.5, 0.5, 0.2, 0.2}}, options),
                                    torch::zeros({1}, torch::kInt64).to(device));
        gt.packed_masks = rf::PackedTargetMasks{
          torch::tensor({{int64_t{0x5a5a}}}, torch::kInt64).to(device), 4, 4};
        const auto target_mask =
            torch::tensor({{0., 1., 0., 1.}, {1., 0., 1., 0.}, {0., 1., 0., 1.}, {1., 0., 1., 0.}},
                          options)
                .view({1, 1, 4, 4});
        const int64_t count = std::max<int64_t>(4, 16 / ratio),
                      selected_count = static_cast<int64_t>(0.75 * static_cast<double>(count));
        // Explicit nonuniform draws are identical for native/reference and every device.
        const auto coordinates = [&](int64_t n) {
          return (torch::arange(n * 2, torch::kFloat32) * 0.173 + 0.037)
              .remainder(1)
              .reshape({1, n, 2})
              .to(device);
        };
        rf::LayerMaskSamples supplied{coordinates(16 / ratio), coordinates(count * 3),
                                      coordinates(count - selected_count)};
        std::array<rf::LayerMaskSamples, 3> samples{supplied, supplied, supplied};
        std::array<std::vector<torch::Tensor>, 3> leaves;
        std::array<torch::Tensor, 3> totals;
        for (int route = 0; route < 3; ++route) {
          ml_cuda::TorchAutocastScope forward_scope(amp != torch::kFloat32, amp);
          auto logits = torch::tensor({{{0.37, -0.61}}}, options).set_requires_grad(true);
          auto spatial = (torch::arange(16, options).reshape({1, 1, 4, 4}) * 0.13 - 0.9)
                             .set_requires_grad(true);
          auto query = torch::full({1, 1, 1}, 0.83, options).set_requires_grad(true);
          auto bias = torch::full({1}, 0.17, options).set_requires_grad(true);
          leaves[route] = {logits, spatial};
          if (sparse) {
            leaves[route].push_back(query);
            leaves[route].push_back(bias);
          }
          if (route < 2) {
            config.use_jit_traced_loss_ops = route == 0;
            rf::ModelOutputs output;
            output.main.pred_logits = logits;
            output.main.pred_boxes = gt.all_boxes.unsqueeze(0);
            set_mask_layers(output, sparse, spatial, query, bias);
            rf::DetectionStatisticsPacket::Tensors statistics;
            const auto losses = rf::detection_loss_terms(output, gt, config, true,
                                                         torch::full({}, denominator, options),
                                                         samples, &statistics);
            require_stock_loss_vocabulary(losses, 1, true, true);
            REQUIRE(rf::DetectionStatisticsPacket::get<
                        ^^rf::DetectionSufficientStatistics::matched_count>(statistics)
                        .item<float>() == 1.F);
            REQUIRE(rf::DetectionStatisticsPacket::get<
                        ^^rf::DetectionSufficientStatistics::image_count>(statistics)
                        .item<float>() == 1.F);
            for (const auto& statistic : statistics) {
              REQUIRE(statistic.defined());
              REQUIRE_FALSE(statistic.requires_grad());
            }
            totals[route] = rf::weighted_detection_loss(losses, config, device);
            if (route == 0) {
              // Exercise failure and old-signature reuse in this very criterion workspace.
              auto& slot = workspace.loss_cache().sigmoid_focal;
              const auto original = slot.identity();
              if (change > 0) {
                const bool changed_context = device.is_cuda() && change <= 4;
                const bool changed_alpha = change == 3 || change == 4;
                if (changed_context || changed_alpha)
                  REQUIRE(original != prior_identity);
                else
                  REQUIRE(original == prior_identity);
              }
              const auto labels = torch::tensor({{{1., 0.}}}, options);
              {
                ml_cuda::TorchAutocastScope rejected_scope(amp == torch::kFloat32,
                                                           torch::kBFloat16);
                REQUIRE_THROWS(slot.invoke(
                    "__torch__.RejectedCriterionTrace", {alpha + 0.1, 3.0},
                    [](const torch::Tensor&, const torch::Tensor&) -> torch::Tensor {
                      throw std::runtime_error("replacement failure");
                    },
                    logits.to(torch::kFloat64), labels.to(torch::kFloat64)));
              }
              REQUIRE(slot.identity() == original);
              const auto reused = rf::detection_loss_terms(
                  output, gt, config, true, torch::full({}, denominator, options), samples);
              require_stock_loss_vocabulary(reused, 1, true, true);
              REQUIRE(slot.identity() == original);
              REQUIRE(torch::allclose(
                  totals[route], rf::weighted_detection_loss(reused, config, device), 1e-5, 1e-6));
              // Gamma is fixed at two by the criterion. Mutate the same slot through its
              // ordinary semantic API, then prove criterion restoration replaces it.
              if (change == 3) {
                const auto changed = slot.invoke(
                    "__torch__.ChangedCriterionGamma", {alpha, 3.0},
                    [alpha](const torch::Tensor& x, const torch::Tensor& y) {
                      return rf::testsupport::reference_focal_elements(x, y, alpha, 3)
                          .mean(1)
                          .sum();
                    },
                    logits, labels);
                REQUIRE(slot.identity() != original);
                const auto reference =
                    rf::testsupport::reference_focal_elements(logits, labels, alpha, 3)
                        .mean(1)
                        .sum();
                REQUIRE(torch::allclose(changed, reference, 1e-5, 1e-6));
                ml_cuda::TorchAutocastScope backward_scope(false, torch::kFloat32);
                REQUIRE(torch::allclose(torch::autograd::grad({changed}, {logits}, {}, true)[0],
                                        torch::autograd::grad({reference}, {logits}, {}, true)[0],
                                        1e-5, 1e-6));
              }
              const auto restored = rf::detection_loss_terms(
                  output, gt, config, true, torch::full({}, denominator, options), samples);
              if (change != 3)
                REQUIRE(slot.identity() == original);
              const auto restored_total = rf::weighted_detection_loss(restored, config, device),
                         reused_total = rf::weighted_detection_loss(reused, config, device);
              REQUIRE(torch::allclose(totals[route], restored_total, 1e-5, 1e-6));
              ml_cuda::TorchAutocastScope backward_scope(false, torch::kFloat32);
              const auto reused_gradients =
                             torch::autograd::grad({reused_total}, leaves[route], {}, true),
                         restored_gradients =
                             torch::autograd::grad({restored_total}, leaves[route], {}, true);
              const auto original_gradients =
                  torch::autograd::grad({totals[route]}, leaves[route], {}, true);
              for (const auto* gradients : {&reused_gradients, &original_gradients})
                for (size_t i = 0; i < leaves[route].size(); ++i)
                  REQUIRE(torch::allclose((*gradients)[i], restored_gradients[i], 2e-5, 2e-6));
            }
          } else {
            // Upstream projects each matched layer independently. Reusing one AMP
            // contraction with a tripled cotangent moves its Half rounding boundary.
            totals[route] = torch::zeros({}, options);
            for (const auto& layer_samples : samples) {
              const auto dense =
                  sparse
                      ? (torch::einsum("chw,nc->nhw", {spatial[0], query[0]}) + bias).unsqueeze(1)
                      : spatial;
              const auto uncertainty =
                  reference_mask_sample(dense.detach(), layer_samples.uncertain_candidates, false)
                      .abs()
                      .neg();
              const auto indices = std::get<1>(uncertainty.topk(selected_count, 1));
              const auto coords = torch::cat({layer_samples.uncertain_candidates[0]
                                                  .index_select(0, indices.flatten())
                                                  .unsqueeze(0),
                                              layer_samples.uncertain_random},
                                             1);
              const auto prediction = reference_mask_sample(dense, coords, false),
                         labels = reference_mask_sample(target_mask, coords, true);
              REQUIRE(
                  torch::equal(rf::sample_target_masks(*gt.packed_masks,
                                                       torch::zeros({1}, torch::kInt64).to(device),
                                                       coords, "uncertain labels"),
                               labels));
              const auto [bce_sum, dice_sum] = reference_mask_sums(prediction, labels);
              const auto bce = bce_sum / denominator, dice = dice_sum / denominator;
              const auto classes = torch::tensor({{{1., 0.}}}, options);
              const auto ce =
                  rf::testsupport::reference_focal_elements(logits, classes, alpha, 2).sum() /
                  denominator;
              totals[route] = totals[route] + 1.3 * ce + 2.1 * bce + 0.7 * dice;
            }
          }
        }
        std::array<std::vector<torch::Tensor>, 3> gradients;
        for (int route = 0; route < 3; ++route)
          gradients[route] = torch::autograd::grad({totals[route]}, leaves[route]);
        for (int route = 0; route < 2; ++route) {
          REQUIRE(torch::allclose(totals[route], totals[2], 2e-5, 2e-6));
          for (size_t i = 0; i < leaves[route].size(); ++i) {
            CAPTURE(route, i, gradients[route][i], gradients[2][i]);
            REQUIRE(torch::allclose(gradients[route][i], gradients[2][i], 2e-5, 2e-6));
          }
        }
      }
}

TEST_CASE("Loss contraction cache follows effective CUDA precision with outstanding backwards",
          kParityTags) {
  tensor_fixture::FullMatrixPrecision precision;
  rf::testsupport::MatcherExecutionFixture fixture;
  auto& workspace = fixture.workspace;

  struct Context {
    bool enabled;
    c10::ScalarType dtype;
  };

  const std::array<Context, 7> contexts{{{false, torch::kFloat16},
                                         {false, torch::kBFloat16},
                                         {true, torch::kFloat16},
                                         {true, torch::kFloat16},
                                         {true, torch::kBFloat16},
                                         {true, torch::kFloat16},
                                         {false, torch::kFloat16}}};
  const auto recorded = [](const torch::Tensor& x, const torch::Tensor& y) {
    const auto p = x.sigmoid();
    return 1 - (2 * torch::einsum("nc,mc->nm", {p, y}) + 1) /
                   (p.sum(1).unsqueeze(1) + y.sum(1).unsqueeze(0) + 1);
  };
  for (const auto device : tensor_fixture::available_devices()) {
    struct Pending {
      std::vector<torch::Tensor> executions;
      torch::Tensor expected;
      std::vector<torch::Tensor> inputs, reference;
      double relative, absolute;
    };

    std::vector<Pending> pending;
    auto& slot = workspace.loss_cache().batch_dice;
    for (size_t index = 0; index < contexts.size(); ++index) {
      const auto context = contexts[index];
      CAPTURE(device, index, context.enabled, context.dtype);
      const bool amp = device.is_cuda() && context.enabled;
      const double relative = amp ? (context.dtype == torch::kBFloat16 ? 0.02 : 0.002) : 2e-5;
      const double absolute = relative * 0.1;
      const auto options = torch::TensorOptions().device(device).dtype(torch::kFloat32);
      const int64_t points = 3 + static_cast<int64_t>(index % 2);
      auto x = (torch::arange(2 * points, options).reshape({2, points}) * 0.13713 - 0.61917)
                   .set_requires_grad(true);
      auto y = (torch::arange(3 * points, options).reshape({3, points}) * 0.03171 + 0.17319)
                   .set_requires_grad(true);
      auto a = independent_leaf(x), b = independent_leaf(y);
      torch::Tensor actual, expected;
      std::vector<torch::Tensor> executions;
      {
        // Set the inactive dtype explicitly as well: it must not cause replacement.
        ml_cuda::TorchAutocastScope dtype_scope(true, context.dtype);
        ml_cuda::TorchAutocastScope forward_scope(context.enabled, context.dtype);
        const auto previous = slot.identity();
        actual = slot.invoke("__torch__.PrecisionBatchDice", recorded, x, y);
        if (index > 0) {
          const auto prior = contexts[index - 1];
          const bool incompatible =
              device.is_cuda() && (prior.enabled != context.enabled ||
                                   (context.enabled && prior.dtype != context.dtype));
          if (incompatible)
            REQUIRE(slot.identity() != previous);
          else
            REQUIRE(slot.identity() == previous);
        }
        const auto identity = slot.identity();
        const auto reused = slot.invoke("__torch__.PrecisionBatchDice", recorded, x, y);
        REQUIRE(slot.identity() == identity);
        REQUIRE(torch::allclose(actual, reused, relative, absolute));
        executions = {actual, reused};
        const auto p = a.sigmoid();
        expected = 1 - (2 * torch::matmul(p, b.transpose(0, 1)) + 1) /
                           (p.sum(1).unsqueeze(1) + b.sum(1).unsqueeze(0) + 1);
        REQUIRE(torch::allclose(actual, expected, relative, absolute));
        if (device.is_cuda()) {
          // Change only execution context: failure must leave the full prior key usable.
          {
            ml_cuda::TorchAutocastScope rejected_scope(!context.enabled, torch::kBFloat16);
            REQUIRE_THROWS(slot.invoke(
                "__torch__.RejectedPrecisionBatchDice",
                [](const torch::Tensor&, const torch::Tensor&) -> torch::Tensor {
                  throw std::runtime_error("precision candidate failure");
                },
                x, y));
          }
          REQUIRE(slot.identity() == identity);
          const auto after_failure = slot.invoke("__torch__.PrecisionBatchDice", recorded, x, y);
          REQUIRE(slot.identity() == identity);
          CAPTURE(actual, after_failure, (after_failure - actual).abs().max().item<double>());
          // Optimized execution contracts Half/BFloat16 arithmetic differently;
          // the cache identity is exact, while equation/VJP parity is dtype bounded.
          REQUIRE(torch::allclose(after_failure, expected, relative, absolute));
          executions.push_back(after_failure);
        }
      }
      pending.push_back({std::move(executions), expected, {x, y}, {a, b}, relative, absolute});
    }
    // Every old graph remains differentiable after its slot has been replaced.
    for (const auto& value : pending) {
      const auto expected = torch::autograd::grad({value.expected.sum()}, value.reference);
      for (const auto& execution : value.executions) {
        const auto actual = torch::autograd::grad({execution.sum()}, value.inputs);
        for (size_t i = 0; i < actual.size(); ++i)
          REQUIRE(torch::allclose(actual[i], expected[i], value.relative, value.absolute));
      }
    }
  }
}

TEST_CASE("Weighted matcher preserves nonfinite costs until full-domain sanitization",
          kParityTags) {
  tensor_fixture::FullMatrixPrecision precision;
  for (const auto device : tensor_fixture::available_devices())
    for (int scenario = 0; scenario < 8; ++scenario)
      for (bool sparse : {false, true}) {
        if (sparse && scenario >= 3)
          continue;
        auto logits_cpu =
            torch::tensor({{{0.4F, -0.2F}, {0.8F, 0.1F}}, {{-0.3F, 0.7F}, {0.2F, -0.9F}}});
        if (scenario == 1)
          logits_cpu.index_put_({0, 0, 0}, std::numeric_limits<float>::quiet_NaN());
        if (scenario == 2) {
          logits_cpu.index_put_({0, 0, 0}, std::numeric_limits<float>::infinity());
          logits_cpu.index_put_({1, 1, 1}, -std::numeric_limits<float>::infinity());
        }
        if (scenario == 6)
          logits_cpu.add_(4);  // Entire finite classification domain is negative.
        if (scenario == 7) {
          logits_cpu = torch::tensor({{{-20.F, 5.F}, {-15.F, 3.F}}, {{4.F, -18.F}, {5.F, -16.F}}});
          logits_cpu.index_put_({0, 0, 0}, std::numeric_limits<float>::quiet_NaN());
        }
        if (scenario == 3)
          logits_cpu.fill_(std::numeric_limits<float>::quiet_NaN());
        rf::ModelOutputs outputs;
        outputs.main.pred_logits = logits_cpu.repeat({1, 2, 1}).to(device);
        outputs.main.pred_boxes =
            torch::tensor({{{0.2F, 0.2F, 0.1F, 0.1F}, {0.8F, 0.8F, 0.2F, 0.2F}},
                           {{0.3F, 0.7F, 0.2F, 0.3F}, {0.7F, 0.2F, 0.1F, 0.2F}}})
                .to(device);
        outputs.main.pred_boxes = outputs.main.pred_boxes.repeat({1, 2, 1});
        rf::PreparedTargets gt;
        gt.all_boxes = torch::tensor({{0.2F, 0.2F, 0.1F, 0.1F},
                                      {0.8F, 0.8F, 0.2F, 0.2F},
                                      {0.3F, 0.7F, 0.2F, 0.3F},
                                      {0.7F, 0.2F, 0.1F, 0.2F}})
                           .to(device);
        gt.all_labels = torch::tensor({0, 1, 0, 1}, torch::kInt64).to(device);
        gt.counts = {2, 2};
        gt.offsets = {0, 2};
        gt.batch_size = 2;
        rf::DetectionConfig config;
        config.num_classes = 2;
        config.group_detr = 2;
        config.set_cost_class = scenario == 4   ? std::numeric_limits<float>::max()
                                : scenario == 7 ? std::numeric_limits<float>::max() / 8
                                                : 2;
        config.set_cost_bbox = scenario >= 6 ? 0 : 5;
        config.set_cost_giou = scenario >= 6 ? 0 : 2;
        config.use_jit_traced_loss_ops = false;
        const auto l = logits_cpu.repeat({1, 2, 1}).flatten(0, 1), probability = l.sigmoid();
        const auto class_cost = (0.25 * (1 - probability).square() * torch::softplus(-l) -
                                 0.75 * probability.square() * torch::softplus(l))
                                    .index_select(1, gt.all_labels.cpu());
        const auto boxes = outputs.main.pred_boxes.cpu().flatten(0, 1),
                   target_boxes = gt.all_boxes.cpu();
        const auto delta = (boxes.unsqueeze(1) - target_boxes.unsqueeze(0)).abs().sum(-1);
        const auto a = reference_corners(boxes).unsqueeze(1).expand({8, 4, 4}),
                   b = reference_corners(target_boxes).unsqueeze(0).expand({8, 4, 4});
        auto cost = config.set_cost_bbox * delta + config.set_cost_class * class_cost -
                    config.set_cost_giou * reference_giou(a, b);
        rf::LayerMaskSamples samples;
        if (scenario < 3) {
          config.include_masks = true;
          config.mask_point_sample_ratio = 4;
          samples.matcher =
              torch::tensor(
                  {{{0.125F, 0.125F}, {0.375F, 0.375F}, {0.625F, 0.625F}, {0.875F, 0.875F}}})
                  .to(device);
          outputs.main.pred_masks =
              (torch::arange(128, torch::kFloat32).reshape({2, 4, 4, 4}) * 0.03 - 1.7).to(device);
          gt.packed_masks = rf::PackedTargetMasks{
            torch::tensor({{int64_t{0x5a5a}}, {int64_t{0xa5a5}}, {int64_t{0xffff}}, {int64_t{0}}},
                          torch::kInt64)
                .to(device),
            4, 4};
          const auto predictions =
              F::grid_sample(outputs.main.pred_masks->cpu().reshape({8, 1, 4, 4}),
                             (2 * samples.matcher.cpu() - 1).unsqueeze(2).expand({8, 4, 1, 2}),
                             F::GridSampleFuncOptions()
                                 .mode(torch::kBilinear)
                                 .padding_mode(torch::kBorder)
                                 .align_corners(false))
                  .reshape({8, 4});
          const auto labels = torch::tensor({{0.F, 0.F, 0.F, 0.F},
                                             {1.F, 1.F, 1.F, 1.F},
                                             {1.F, 1.F, 1.F, 1.F},
                                             {0.F, 0.F, 0.F, 0.F}});
          REQUIRE(torch::equal(
              rf::sample_target_masks(*gt.packed_masks, torch::arange(4, torch::kInt64).to(device),
                                      samples.matcher, "matcher fixture")
                  .cpu(),
              labels));
          const auto ce = (torch::softplus(-predictions).unsqueeze(1) * labels.unsqueeze(0) +
                           torch::softplus(predictions).unsqueeze(1) * (1 - labels).unsqueeze(0))
                              .mean(-1);
          const auto probabilities = predictions.sigmoid();
          const auto dice =
              1 - (2 * (probabilities.unsqueeze(1) * labels.unsqueeze(0)).sum(-1) + 1) /
                      (probabilities.sum(-1).unsqueeze(1) + labels.sum(-1).unsqueeze(0) + 1);
          cost += config.mask_ce_loss_coef * ce + config.mask_dice_loss_coef * dice;
          if (sparse) {
            outputs.main.sparse_pred_masks = rf::SparsePredMasks{
              *outputs.main.pred_masks,
              torch::eye(4, outputs.main.pred_logits.options()).unsqueeze(0).expand({2, 4, 4}),
              torch::zeros({1}, outputs.main.pred_logits.options())};
            outputs.main.pred_masks.reset();
          }
        }
        if (scenario == 5) {
          // A positive ratio above area produces zero matcher points: BCE divides
          // zero by zero, and its weighted nonfinite term participates even at zero.
          config.include_masks = true;
          config.mask_point_sample_ratio = 17;
          config.mask_ce_loss_coef = 0;
          config.mask_dice_loss_coef = 1;
          outputs.main.pred_masks = torch::ones({2, 4, 4, 4}, outputs.main.pred_logits.options());
          gt.packed_masks = rf::PackedTargetMasks{
            torch::zeros({4, 1}, torch::TensorOptions().device(device).dtype(torch::kInt64)), 4, 4};
          cost = cost + torch::full_like(cost, std::numeric_limits<float>::quiet_NaN());
        }
        if (scenario == 6)
          REQUIRE(cost.lt(0).all().item<bool>());
        const auto finite = torch::isfinite(cost);
        if (!finite.all().item<bool>()) {
          float sentinel = std::numeric_limits<float>::max();
          if (finite.any().item<bool>()) {
            const auto values = cost.index({finite});
            const auto proposed = values.max() + values.abs().max() + 1;
            if (scenario == 7)
              REQUIRE_FALSE(torch::isfinite(proposed).item<bool>());
            if (torch::isfinite(proposed).item<bool>())
              sentinel = proposed.item<float>();
          }
          cost = torch::where(finite, cost, torch::full_like(cost, sentinel));
        }
        const auto pairs = rf::matcher_indices(outputs, gt, config, true, samples);
        for (int image = 0; image < 2; ++image)
          for (int group = 0; group < 2; ++group) {
            const auto matrix = cost.narrow(0, image * 4 + group * 2, 2)
                                    .narrow(1, image * 2, 2)
                                    .to(torch::kFloat64);
            const double diagonal =
                matrix.index({0, 0}).item<double>() + matrix.index({1, 1}).item<double>();
            const double crossed =
                matrix.index({0, 1}).item<double>() + matrix.index({1, 0}).item<double>();
            const auto row = pairs[image].first.cpu().narrow(0, group * 2, 2),
                       column = pairs[image].second.cpu().narrow(0, group * 2, 2);
            REQUIRE(torch::equal(row, torch::tensor({group * 2, group * 2 + 1}, torch::kInt64)));
            REQUIRE(
                torch::equal(column, torch::tensor(diagonal <= crossed ? std::vector<int64_t>{0, 1}
                                                                       : std::vector<int64_t>{1, 0},
                                                   torch::kInt64)));
          }
      }
}

TEST_CASE("Selected encoder memory reduces pointwise head work with equal all-position VJPs",
          kParityTags) {
  tensor_fixture::FullMatrixPrecision precision;
  for (int64_t spatial : {2, 3, 7})
    for (int64_t groups : {1, 2})
      for (bool reparam : {false, true}) {
        rf::RfDetrMlp head(2, 3, 4, 3);
        tensor_fixture::affine_parameters(*head, 0.037, 0.11);
        auto reference_weights = tensor_fixture::independent_parameters(*head);
        auto memory =
            (torch::arange(groups * spatial * 2, torch::kFloat32).reshape({groups, spatial, 2}) *
                 0.071 -
             0.3)
                .set_requires_grad(true);
        auto proposals =
            (torch::arange(groups * spatial * 4, torch::kFloat32).reshape({groups, spatial, 4}) *
                 0.003 +
             0.2)
                .set_requires_grad(true);
        auto reference_memory = independent_leaf(memory),
             reference_proposals = independent_leaf(proposals);
        const auto scores =
            memory.detach().select(-1, 0) * -0.7 + memory.detach().select(-1, 1) * 0.2;
        const auto selected = std::get<1>(scores.topk(std::min<int64_t>(spatial, 3), 1));
        const auto gather = [&](const torch::Tensor& tensor) {
          return tensor.gather(
              1, selected.unsqueeze(-1).expand({groups, selected.size(1), tensor.size(2)}));
        };
        const auto refine = [=](const torch::Tensor& base, const torch::Tensor& delta) {
          return reparam ? rf::testsupport::reference_reparam_boxes(base, delta)
                         : (delta + base).sigmoid();
        };
        const auto actual = refine(gather(proposals), head->forward(gather(memory)));
        auto all_delta = reference_memory;
        for (int layer = 0; layer < 3; ++layer) {
          const auto prefix = "layers." + std::to_string(layer);
          all_delta = torch::matmul(all_delta, reference_weights.at(prefix + ".weight").t()) +
                      reference_weights.at(prefix + ".bias");
          if (layer < 2)
            all_delta = torch::relu(all_delta);
        }
        const auto expected = gather(refine(reference_proposals, all_delta));
        REQUIRE(torch::allclose(actual, expected, 1e-5, 1e-6));
        REQUIRE_FALSE(gather(proposals).detach().requires_grad());
        tensor_fixture::backward_squared({actual, expected});
        tensor_fixture::require_gradients_close(
            {{memory, reference_memory}, {proposals, reference_proposals}}, 1e-5, 1e-6);
        for (const auto& parameter : head->named_parameters())
          REQUIRE(torch::allclose(parameter.value().grad(),
                                  reference_weights.at(parameter.key()).grad(), 1e-5, 1e-6));
      }
}

TEST_CASE("Full mask block retains upstream AMP derivatives through an AdamW update", kParityTags) {
  tensor_fixture::FullMatrixPrecision precision;
  for (const bool selective : {false, true})
    for (const auto device : tensor_fixture::available_devices())
      for (const auto dtype : {torch::kFloat32, torch::kFloat16, torch::kBFloat16}) {
        if (device.is_cpu() && dtype != torch::kFloat32)
          continue;
        CAPTURE(selective, device, dtype);
        rf::DepthwiseConvBlock block(2, 0.3);
        rf::detail::SelectiveTensorRegion region("depthwise_tail_oracle");
        region.prepare(true, selective, 1);
        block->to(device);
        tensor_fixture::affine_parameters(*block, 0.031713, 0.113719);
        auto input =
            (torch::arange(18, torch::TensorOptions().device(device).dtype(torch::kFloat32))
                     .reshape({1, 2, 3, 3}) *
                 0.071371 -
             0.3)
                .set_requires_grad(true);
        auto x = independent_leaf(input);
        auto weights = tensor_fixture::independent_parameters(*block);
        torch::Tensor actual, rounded;
        {
          ml_cuda::TorchAutocastScope scope(dtype != torch::kFloat32, dtype);
          const auto convolved =
              rf::segmentation_depthwise(input, block->dwconv->weight, block->dwconv->bias);
          for (int execution = 0; execution < (selective ? 4 : 1); ++execution) {
            actual = region
                         .invoke(true, {input, convolved}, {block.get()},
                                 [&](const auto& tensors) {
                                   return rf::detail::SelectiveTensorRegion::Tensors{
                                     block->pointwise_tail(tensors[0], tensors[1])};
                                 })
                         .front();
          }
          // CLEANUP-IGNORE: Autocast forward here and original-precision convolution below deliberately define different halves of the custom derivative.
          rounded =
              F::conv2d(x, weights.at("dwconv.weight"),
                        F::Conv2dFuncOptions().bias(weights.at("dwconv.bias")).padding(1).groups(2))
                  .detach();
        }
        // Reference custom derivative: original FP32 operands differentiated by
        // ordinary convolution, with the actual autocast forward value substituted.
        const auto convolution =
            F::conv2d(x, weights.at("dwconv.weight"),
                      F::Conv2dFuncOptions().bias(weights.at("dwconv.bias")).padding(1).groups(2));
        auto tail = (convolution + (rounded.to(torch::kFloat32) - convolution.detach()))
                        .to(rounded.scalar_type())
                        .permute({0, 2, 3, 1});
        torch::Tensor expected;
        {
          ml_cuda::TorchAutocastScope scope(dtype != torch::kFloat32, dtype);
          tail = F::layer_norm(tail, F::LayerNormFuncOptions({2})
                                         .weight(weights.at("norm.weight"))
                                         .bias(weights.at("norm.bias"))
                                         .eps(1e-6));
          tail = torch::linear(tail, weights.at("pwconv1.weight"), weights.at("pwconv1.bias"));
          tail = torch::gelu(tail);
          expected = (tail * weights.at("gamma")).permute({0, 3, 1, 2}) + x;
        }
        // Use the upstream layer-normalization primitive: a manual variance VJP's
        // near-zero rounding can change the first AdamW update's sign.
        const double tolerance = dtype == torch::kBFloat16  ? 0.02
                                 : dtype == torch::kFloat16 ? 0.002
                                                            : 1e-5;
        REQUIRE(torch::allclose(actual, expected, tolerance, tolerance));
        tensor_fixture::backward_squared({actual, expected});
        REQUIRE(torch::allclose(input.grad(), x.grad(), tolerance, tolerance));
        std::unordered_map<std::string, torch::Tensor> updated;
        for (const auto& parameter : block->named_parameters()) {
          const auto& reference = weights.at(parameter.key());
          REQUIRE(
              torch::allclose(parameter.value().grad(), reference.grad(), tolerance, tolerance));
          updated.emplace(parameter.key(),
                          reference.detach() * (1 - 0.003 * 0.07) -
                              0.003 * reference.grad() / (reference.grad().abs() + 1e-8));
        }
        torch::optim::AdamW optimizer(block->parameters(),
                                      torch::optim::AdamWOptions(0.003).weight_decay(0.07));
        optimizer.step();
        for (const auto& parameter : block->named_parameters()) {
          CAPTURE(parameter.key(), parameter.value(), updated.at(parameter.key()));
          REQUIRE(torch::allclose(parameter.value(), updated.at(parameter.key()), tolerance,
                                  tolerance));
        }
      }
}

TEST_CASE("Depthwise saved operands support accumulation optional bias and version checks",
          kParityTags) {
  auto x = torch::ones({1, 2, 3, 3}).set_requires_grad(true),
       weight = torch::full({2, 1, 3, 3}, 0.13717).set_requires_grad(true);
  const auto first = rf::segmentation_depthwise(x, weight, {});
  const auto second = rf::segmentation_depthwise(x * 2, weight, {});
  (second.sum() + first.sum()).backward();
  REQUIRE(weight.grad().defined());
  REQUIRE(x.grad().defined());
  auto frozen = weight.detach();
  auto live = independent_leaf(x);
  rf::segmentation_depthwise(live, frozen, {}).sum().backward();
  REQUIRE(live.grad().defined());
  REQUIRE_FALSE(frozen.grad().defined());
  const auto outstanding = rf::segmentation_depthwise(live, weight, {});
  {
    torch::NoGradGuard guard;
    weight.add_(0.1);
  }
  REQUIRE_THROWS(outstanding.sum().backward());
  tensor_fixture::FullMatrixPrecision precision;
  for (const auto device : tensor_fixture::available_devices())
    for (const int selected : {0, 1, 2}) {
      CAPTURE(device, selected);
      const auto options = torch::TensorOptions().device(device).dtype(torch::kFloat32);
      auto input =
          torch::sin(torch::arange(18, options)).reshape({1, 2, 3, 3}).set_requires_grad(true);
      auto kernel =
          torch::cos(torch::arange(18, options)).reshape({2, 1, 3, 3}).set_requires_grad(true);
      auto incoming =
          (torch::arange(18, options) * .03 + .1).reshape_as(input).set_requires_grad(true);
      auto reference_input = independent_leaf(input), reference_kernel = independent_leaf(kernel),
           reference_incoming = independent_leaf(incoming);
      const auto differentiated_vjp = [&](const torch::Tensor& output, const torch::Tensor& value,
                                          const torch::Tensor& filter,
                                          const torch::Tensor& cotangent) {
        std::vector<torch::Tensor> operands;
        if (selected != 1)
          operands.push_back(value);
        if (selected != 0)
          operands.push_back(filter);
        const auto first_gradients =
            torch::autograd::grad({output}, operands, {cotangent}, true, true);
        auto objective = first_gradients.front().square().sum();
        for (std::size_t index = 1; index < first_gradients.size(); ++index)
          objective = objective + first_gradients[index].square().sum();
        return torch::autograd::grad({objective}, {value, filter, cotangent}, {}, false, false,
                                     true);
      };
      const auto actual = differentiated_vjp(rf::segmentation_depthwise(input, kernel, {}), input,
                                             kernel, incoming);
      const auto expected =
          differentiated_vjp(reference_depthwise(reference_input, reference_kernel, {}),
                             reference_input, reference_kernel, reference_incoming);
      for (std::size_t index = 0; index < actual.size(); ++index) {
        REQUIRE(actual[index].defined() == expected[index].defined());
        if (actual[index].defined())
          REQUIRE(torch::allclose(actual[index], expected[index], 1e-5, 1e-5));
      }
    }
}
}  // namespace

TEST_CASE("Packed mask admission rejects malformed extents and CPU logical indices", kParityTags) {
  for (const auto device : tensor_fixture::available_devices())
    for (int malformed = 0; malformed < 3; ++malformed) {
      auto gt = one_image_targets(torch::ones({2, 4}).to(device),
                                  torch::zeros({2}, torch::kInt64).to(device));
      gt.packed_masks = rf::PackedTargetMasks{
        torch::zeros({malformed == 0 ? 1 : 2, malformed == 1 ? 0 : 1}, torch::kInt64).to(device), 4,
        malformed == 2 ? 17 : 4};
      rf::ModelOutputs output;
      output.main.pred_logits = torch::zeros({1, 2, 1}).to(device);
      output.main.pred_boxes = torch::ones({1, 2, 4}).to(device);
      output.main.pred_masks = torch::ones({1, 2, 4, 4}).to(device);
      rf::DetectionConfig config;
      config.include_masks = true;
      config.num_classes = 1;
      config.group_detr = 1;
      REQUIRE_THROWS_AS(rf::matcher_indices(output, gt, config, true), std::invalid_argument);
    }
  rf::PackedTargetMasks packed{torch::zeros({1, 1}, torch::kInt64), 4, 4};
  for (int64_t index : {-1, 1, 2})
    REQUIRE_THROWS_AS(rf::sample_target_masks(packed, torch::tensor({index}, torch::kInt64),
                                              torch::zeros({1, 1, 2}), "invalid fixture"),
                      std::invalid_argument);
  packed.bits = torch::empty({0, 1}, torch::kInt64);
  REQUIRE_THROWS_AS(rf::sample_target_masks(packed, torch::zeros({1}, torch::kInt64),
                                            torch::zeros({1, 0, 2}), "empty invalid fixture"),
                    std::invalid_argument);
  REQUIRE(rf::sample_target_masks(packed, torch::empty({0}, torch::kInt64), torch::zeros({1, 0, 2}),
                                  "empty valid fixture")
              .sizes() == torch::IntArrayRef({0, 0}));
}

TEST_CASE(
    "Stock geometry covers epsilon neighborhoods mixed promotion empty domains and tiny updates",
    kParityTags) {
  tensor_fixture::FullMatrixPrecision precision;
  for (const auto device : tensor_fixture::available_devices())
    for (const auto lhs_type :
         {torch::kFloat16, torch::kBFloat16, torch::kFloat32, torch::kFloat64})
      for (const auto rhs_type : {torch::kFloat32, torch::kFloat64}) {
        const auto lhs_options = torch::TensorOptions().dtype(lhs_type).device(device),
                   rhs_options = torch::TensorOptions().dtype(rhs_type).device(device);
        // Areas straddle the exact 1e-7 denominator clamp, including touching and
        // disjoint/degenerate extents. Casting precedes each literal reference op.
        auto a = torch::tensor({{0., 0., 0., 1.},
                                {0., 0., 0.999e-7, 1.},
                                {0., 0., 1e-7, 1.},
                                {0., 0., 1.001e-7, 1.},
                                {2., 0., 3., 1.}},
                               lhs_options)
                     .set_requires_grad(true);
        auto b = torch::tensor({{0., 0., 0., 1.},
                                {0., 0., 0.999e-7, 1.},
                                {0., 0., 1e-7, 1.},
                                {0., 0., 1.001e-7, 1.},
                                {3., 0., 4., 1.}},
                               rhs_options)
                     .set_requires_grad(true);
        for (bool generalized : {false, true}) {
          CAPTURE(device, lhs_type, rhs_type, generalized);
          const auto actual =
              generalized ? rf::pairwise_generalized_box_iou(a, b) : rf::pairwise_box_iou(a, b);
          auto ra = independent_leaf(a), rb = independent_leaf(b);
          const auto reference = reference_giou(ra, rb, generalized, true);
          REQUIRE(torch::allclose(actual, reference, 1e-5, 1e-6));
          const auto aligned =
              generalized ? rf::aligned_generalized_box_iou(a, b) : rf::aligned_box_iou(a, b);
          REQUIRE(torch::allclose(aligned, reference.diag(), 1e-5, 1e-6));
          const auto gradients = torch::autograd::grad({actual.sum() + aligned.sum()}, {a, b});
          // Aligned and pairwise routes are separate forward graphs upstream too;
          // combining their cotangents before a Half cast changes VJP rounding.
          const auto expected = torch::autograd::grad(
              {reference.sum() + reference_giou(ra, rb, generalized).sum()}, {ra, rb});
          // Half derivatives at 1e-7 may overflow in both implementations. This is
          // equality of the supported dtype expression, not a finite-half claim.
          for (int i = 0; i < 2; ++i) {
            CAPTURE(i, gradients[i], expected[i]);
            REQUIRE(torch::allclose(gradients[i], expected[i], 1e-4, 1e-5, true));
          }
          const auto empty = generalized ? rf::pairwise_generalized_box_iou(a.narrow(0, 0, 0), b)
                                         : rf::pairwise_box_iou(a.narrow(0, 0, 0), b);
          REQUIRE(empty.sizes() == torch::IntArrayRef({0, 5}));
          const auto empty_aligned =
              generalized ? rf::aligned_generalized_box_iou(a.narrow(0, 0, 0), b.narrow(0, 0, 0))
                          : rf::aligned_box_iou(a.narrow(0, 0, 0), b.narrow(0, 0, 0));
          REQUIRE(empty_aligned.numel() == 0);
          const auto fast = generalized ? rf::pairwise_generalized_box_iou(a.detach(), b.detach())
                                        : rf::pairwise_box_iou(a.detach(), b.detach());
          REQUIRE(torch::allclose(fast, reference.detach(), 1e-5, 1e-6));
        }
      }
  for (const auto device : tensor_fixture::available_devices()) {
    auto boxes = torch::tensor({{0., 0., 0., 0.}, {0., 0., 2e-4, 2e-4}},
                               torch::TensorOptions().dtype(torch::kFloat64).device(device))
                     .set_requires_grad(true);
    auto reference = independent_leaf(boxes);
    const auto target = torch::tensor({{0., 0., 0., 0.}, {0., 0., 3e-4, 3e-4}}, boxes.options());
    (1 -
     rf::aligned_generalized_box_iou(rf::box_cxcywh_to_xyxy(boxes), rf::box_cxcywh_to_xyxy(target)))
        .sum()
        .backward();
    (1 - reference_giou(reference_corners(reference), reference_corners(target))).sum().backward();
    const auto expected =
        reference.detach() - 0.0001 * reference.grad() / (reference.grad().abs() + 1e-8);
    torch::optim::AdamW optimizer({boxes}, torch::optim::AdamWOptions(0.0001).weight_decay(0));
    optimizer.step();
    REQUIRE(torch::isfinite(boxes).all().item<bool>());
    REQUIRE(torch::allclose(boxes, expected, 1e-10, 1e-12));
  }
}

TEST_CASE("Explicit criterion samples reject incompatible invocation metadata", kParityTags) {
  rf::ModelOutputs output;
  output.main.pred_logits = torch::zeros({1, 1, 1});
  output.main.pred_boxes = torch::ones({1, 1, 4});
  output.main.pred_masks = torch::zeros({1, 1, 4, 4});
  auto gt = one_image_targets(torch::ones({1, 4}), torch::zeros({1}, torch::kInt64));
  gt.packed_masks = rf::PackedTargetMasks{torch::zeros({1, 1}, torch::kInt64), 4, 4};
  rf::DetectionConfig config;
  config.include_masks = true;
  config.num_classes = 1;
  config.mask_point_sample_ratio = 4;
  std::array<rf::LayerMaskSamples, 2> excessive;
  REQUIRE_THROWS_AS(
      rf::detection_loss_terms(output, gt, config, true, torch::tensor(1.F), excessive),
      std::invalid_argument);
  for (int fault : {0, 1}) {
    rf::LayerMaskSamples samples;
    samples.matcher =
        fault == 0 ? torch::zeros({1, 3, 2}) : torch::zeros({1, 4, 2}, torch::kFloat64);
    REQUIRE_THROWS_AS(rf::matcher_indices(output, gt, config, true, samples),
                      std::invalid_argument);
  }
}

TEST_CASE("DN masks use stock direct equations for fixed samples gradients and updates",
          "[rfdetr][parity][training_supervision]") {
  tensor_fixture::FullMatrixPrecision precision;
  for (const auto& [device, amp] : tensor_fixture::available_amp_precisions()) {
    for (const int64_t population : {1, 3, 5})
      for (const int groups : {1, 2})
        for (const int mode : {0, 1, 2, 3}) {
          const auto options = torch::TensorOptions().device(device).dtype(torch::kFloat32);
          const auto integers = options.dtype(torch::kInt64);
          rf::NativeRfDetrConfig config;
          config.num_classes = 2;
          config.num_queries = 3;
          config.hidden_dim = 4;
          config.group_detr = 1;
          config.task = mmltk::backend::models::rfdetr::ModelTask::Segmentation;
          config.aux_loss = true;
          config.dec_layers = 2;
          config.two_stage = true;
          config.training_supervision.denoising.enabled = true;
          config.training_supervision.denoising.groups = static_cast<std::uint16_t>(groups);
          config.mask_ce_loss_coef = mode & 1 ? 1.7 : 0.0;
          config.mask_dice_loss_coef = mode & 2 ? 2.3 : 0.0;
          config.mask_point_sample_ratio = population == 1 ? 32 : 2;
          rf::TrainingSupervisionImpl owner(config, 1);
          owner.initialize(173);
          owner.to(device);
          auto gt = one_image_targets(torch::full({population + 1, 4}, 0.2F, options),
                                      torch::zeros({population + 1}, integers));
          gt.counts = {population, 0, 1};
          gt.offsets = {0, population, population};
          gt.batch_size = 3;
          gt.target_counts = torch::tensor(gt.counts, integers);
          gt.target_offsets = torch::tensor(gt.offsets, integers);
          auto words = torch::zeros({population + 1, 1}, torch::kInt64);
          auto dense_targets = torch::zeros({population + 1, 1, 4, 4});
          for (int64_t row = 0; row <= population; ++row)
            if (row % 2 == 0) {
              words[row][0] = int64_t{0x5a5a};
              dense_targets[row][0] = torch::tensor({{0.F, 1.F, 0.F, 1.F},
                                                     {1.F, 0.F, 1.F, 0.F},
                                                     {0.F, 1.F, 0.F, 1.F},
                                                     {1.F, 0.F, 1.F, 0.F}});
            }
          gt.packed_masks = rf::PackedTargetMasks{words.to(device), 4, 4};
          dense_targets = dense_targets.to(device);
          const auto prepared =
              owner.prepare_denoising(gt, {173, 2, 1, 7}, device, torch::kFloat32);
          REQUIRE(prepared);
          const auto make_output = [&] {
            rf::ModelOutputs result;
            auto dn = rf::testsupport::denoising_output_fixture(*prepared);
            REQUIRE(dn.groups == groups);
            REQUIRE(dn.queries_per_group == population);
            const auto layer = [&](float shift) {
              rf::DenoisingOutputLayer value;
              value.pred_logits =
                  torch::full({3, groups, population, 2}, shift, options).set_requires_grad(true);
              value.pred_boxes =
                  (prepared->original_boxes + shift * 0.1).detach().set_requires_grad(true);
              value.sparse_pred_masks = rf::SparsePredMasks{
                (torch::arange(96, options).reshape({3, 2, 4, 4}) * 0.037 - 1.1 + shift)
                    .set_requires_grad(true),
                (torch::arange(3 * groups * population * 2, options)
                         .reshape({3, groups * population, 2}) *
                     0.043 -
                 0.7)
                    .set_requires_grad(true),
                torch::full({1}, 0.173, options).set_requires_grad(true)};
              return value;
            };
            dn.main = layer(0.31F);
            dn.aux_outputs.push_back(layer(0.47F));
            result.denoising = std::move(dn);
            result.enc_outputs = rf::OutputLayer{};
            result.enc_outputs->pred_masks =
                torch::ones({3, 3, 4, 4}, options).set_requires_grad(true);
            return result;
          };
          auto actual = make_output(), reference = make_output();
          const int64_t rows = (population + 1) * groups;
          const int64_t points = std::max<int64_t>(4, 16 / config.mask_point_sample_ratio);
          const int64_t important = static_cast<int64_t>(0.75 * static_cast<double>(points));
          const auto coordinates = [&](int64_t count, float shift) {
            return (torch::arange(rows * count * 2, options) * 0.137 + shift)
                .remainder(1.2)
                .sub(0.1)
                .reshape({rows, count, 2});
          };
          const std::array<rf::LayerMaskSamples, 2> samples{
            {{{}, coordinates(points * 3, 0.03F), coordinates(points - important, 0.21F)},
             {{}, coordinates(points * 3, 0.17F), coordinates(points - important, 0.41F)}}};
          const auto count = torch::full({}, population + 1, options);
          rf::TrainingLoss loss;
          torch::Tensor expected = torch::zeros({}, options),
                        expected_ce = torch::zeros({}, options),
                        expected_dice = torch::zeros({}, options);
          {
            ml_cuda::TorchAutocastScope scope(amp != torch::kFloat32, amp);
            loss = owner.loss(actual, gt, {count}, true, samples);
            const std::array<const rf::DenoisingOutputLayer*, 2> layers{
              &reference.denoising->main, &reference.denoising->aux_outputs.front()};
            for (size_t index = 0; index < layers.size(); ++index) {
              const auto& layer = *layers[index];
              {
                ml_cuda::TorchAutocastScope fp32(false, torch::kFloat32);
                const auto probabilities = layer.pred_logits.sigmoid();
                const auto labels = torch::tensor({1.F, 0.F}, options);
                const auto classes = labels * config.focal_alpha * (1 - probabilities).square() *
                                         torch::softplus(-layer.pred_logits) +
                                     (1 - labels) * (1 - config.focal_alpha) *
                                         probabilities.square() *
                                         torch::softplus(layer.pred_logits);
                const auto valid = prepared->valid_slots;
                const auto class_rows =
                    torch::where(valid, classes.sum(-1), torch::zeros_like(valid, options));
                const auto box_rows =
                    torch::where(valid, (layer.pred_boxes - prepared->original_boxes).abs().sum(-1),
                                 torch::zeros_like(valid, options));
                const auto giou_rows =
                    torch::where(valid,
                                 1 - reference_giou(reference_corners(layer.pred_boxes),
                                                    reference_corners(prepared->original_boxes)),
                                 torch::zeros_like(valid, options));
                expected = expected + (config.cls_loss_coef * class_rows.sum() +
                                       config.bbox_loss_coef * box_rows.sum() +
                                       config.giou_loss_coef * giou_rows.sum()) /
                                          (count * groups);
              }
              const auto& sparse = *layer.sparse_pred_masks;
              std::vector<torch::Tensor> selected, selected_targets;
              for (int64_t image = 0; image < 3; ++image)
                for (int64_t group = 0; group < groups; ++group) {
                  const auto n = gt.counts[image];
                  if (n == 0)
                    continue;
                  const auto query = sparse.query_features[image].narrow(0, group * population, n);
                  selected.push_back(torch::matmul(query, sparse.spatial_features[image].flatten(1))
                                         .reshape({n, 1, 4, 4}) +
                                     sparse.bias);
                  selected_targets.push_back(dense_targets.narrow(0, gt.offsets[image], n));
                }
              auto masks = torch::cat(selected), labels = torch::cat(selected_targets);
              const auto uncertainty =
                  -reference_mask_sample(masks.detach(), samples[index].uncertain_candidates, false)
                       .abs();
              const auto top = std::get<1>(uncertainty.topk(important, 1));
              const auto coords =
                  torch::cat({samples[index].uncertain_candidates.gather(
                                  1, top.unsqueeze(-1).expand({rows, important, 2})),
                              samples[index].uncertain_random},
                             1);
              const auto logits = reference_mask_sample(masks, coords, false),
                         truth = reference_mask_sample(labels, coords, true);
              const auto [ce_sum, dice_sum] = reference_mask_sums(logits, truth);
              const auto ce = ce_sum / (count * groups), dice = dice_sum / (count * groups);
              const auto zero = (sparse.spatial_features.sum() + sparse.query_features.sum() +
                                 sparse.bias.sum()) *
                                0.0;
              expected_ce = expected_ce +
                            (config.mask_ce_loss_coef == 0 ? zero : config.mask_ce_loss_coef * ce);
              expected_dice =
                  expected_dice +
                  (config.mask_dice_loss_coef == 0 ? zero : config.mask_dice_loss_coef * dice);
            }
            expected = expected + expected_ce + expected_dice;
          }
          const double tolerance = amp == torch::kFloat32 ? 2e-5 : 3e-2;
          REQUIRE(torch::allclose(loss.mask_ce, expected_ce, tolerance, tolerance));
          REQUIRE(torch::allclose(loss.mask_dice, expected_dice, tolerance, tolerance));
          REQUIRE(torch::allclose(loss.total, expected, tolerance, tolerance));
          REQUIRE(torch::equal(loss.total, loss.denoising));
          loss.total.backward();
          expected.backward();
          REQUIRE_FALSE(actual.enc_outputs->pred_masks->grad().defined());
          const auto check_layer = [&](const rf::DenoisingOutputLayer& a,
                                       const rf::DenoisingOutputLayer& b) {
            const std::array left{a.pred_logits, a.pred_boxes,
                                  a.sparse_pred_masks->spatial_features,
                                  a.sparse_pred_masks->query_features, a.sparse_pred_masks->bias};
            const std::array right{b.pred_logits, b.pred_boxes,
                                   b.sparse_pred_masks->spatial_features,
                                   b.sparse_pred_masks->query_features, b.sparse_pred_masks->bias};
            for (size_t i = 0; i < left.size(); ++i) {
              REQUIRE(left[i].grad().defined());
              REQUIRE(torch::isfinite(left[i].grad()).all().item<bool>());
              REQUIRE(torch::allclose(left[i].grad(), right[i].grad(), tolerance, tolerance));
              torch::NoGradGuard no_grad;
              REQUIRE(torch::allclose(left[i] - 0.01 * left[i].grad(),
                                      right[i] - 0.01 * right[i].grad(), tolerance, tolerance));
            }
            const auto query_gradient =
                a.sparse_pred_masks->query_features.grad().view({3, groups, population, 2});
            REQUIRE(query_gradient[1].count_nonzero().item<int64_t>() == 0);
            if (population > 1)
              REQUIRE(
                  query_gradient[2].narrow(1, 1, population - 1).count_nonzero().item<int64_t>() ==
                  0);
          };
          check_layer(actual.denoising->main, reference.denoising->main);
          check_layer(actual.denoising->aux_outputs.front(),
                      reference.denoising->aux_outputs.front());
          auto missing = gt;
          missing.packed_masks.reset();
          if (mode == 0) {
            auto disabled = make_output();
            // CLEANUP-IGNORE: Exact disabled-mask equality plus cross-mode loss comparison differ from the allclose DN-only assertions.
            const auto without_masks = owner.loss(disabled, missing, {count}, true);
            REQUIRE(torch::equal(without_masks.total, without_masks.classification +
                                                          without_masks.box + without_masks.giou));
            REQUIRE(torch::allclose(without_masks.total, loss.total, tolerance, tolerance));
            without_masks.total.backward();
            for (const auto* layer :
                 {&disabled.denoising->main, &disabled.denoising->aux_outputs.front()}) {
              const auto& masks = *layer->sparse_pred_masks;
              tensor_fixture::require_zero_gradients(
                  {masks.spatial_features, masks.query_features, masks.bias});
            }
          } else
            REQUIRE_THROWS(owner.loss(actual, missing, {count}, true));
        }
  }
}
#if MMLTK_RFDETR_PYTHON_CHECKPOINT_LOADER
TEST_CASE("Pinned upstream GroupPose schema losses initializer and OKS boundaries",
          "[rfdetr][keypoints][upstream_oracle]") {
  namespace support = rf::testsupport;
  using Policy = support::OracleComparisonPolicy;
  const auto requested = support::UpstreamOracle::requested();
  const support::UpstreamOracle oracle(requested);
  const auto archive = oracle.keypoint_archive();
  support::OracleComparison comparison(requested, "keypoint-boundaries", torch::kFloat32,
                                       "actual pinned GroupPose and COCO evaluator boundaries");
  for (const auto& item : oracle.keypoint_cases()) {
    const auto id = item.at("id").get<std::string>();
    const auto counts = item.at("counts").get<std::vector<std::uint16_t>>();
    const rf::KeypointTensorLayout layout(counts);
    comparison.compare(id + "/active", layout.active_mask(), archive.tensor(id + "/active"),
                       Policy::Exact);
    comparison.compare(id + "/class_mask", layout.class_mask(), archive.tensor(id + "/class_mask"),
                       Policy::Exact);
    const auto padded = layout.pad(archive.tensor(id + "/compact"));
    comparison.compare(id + "/padded", padded, archive.tensor(id + "/padded"), Policy::Exact);
    comparison.compare(id + "/class_logits",
                       layout.class_logits(padded, layout.active_mask(), counts.size()),
                       archive.tensor(id + "/class_logits"), Policy::Value);
    for (const int n : {0, 2}) {
      const auto prefix = id + "/targets-" + std::to_string(n) + "/";
      auto predictions = archive.tensor(prefix + "predictions").clone().set_requires_grad(true);
      const auto targets = archive.tensor(prefix + "targets"),
                 labels = archive.tensor(prefix + "labels"),
                 areas = archive.tensor(prefix + "areas");
      const auto losses = rf::keypoint_losses(predictions, targets, labels, areas, layout);
      const auto costs =
          rf::keypoint_matching_cost(predictions.unsqueeze(0), targets, labels, areas, layout);
      auto total = predictions.sum() * 0;
      rf::KeypointLossPacket::visit([&]<auto Member, std::size_t Index> {
        const auto suffix = std::to_string(Index);
        comparison.compare(prefix + "loss/" + suffix, losses.*Member,
                           archive.tensor(prefix + "loss/" + suffix), Policy::Value);
        comparison.compare(prefix + "cost/" + suffix, costs.*Member,
                           archive.tensor(prefix + "cost/" + suffix), Policy::Value);
        total = total + (losses.*Member).sum();
      });
      total.backward();
      comparison.compare(prefix + "gradient", predictions.grad(),
                         archive.tensor(prefix + "gradient"), Policy::Derivative);
    }
  }
  rf::detail::ConditionalQueryInitializer initializer(16, 5, 8);
  {
    torch::NoGradGuard guard;
    for (const auto& parameter : initializer.named_parameters())
      parameter.value().copy_(archive.tensor("initializer/parameter/" + parameter.key()));
  }
  auto input = archive.tensor("initializer/input").clone().set_requires_grad(true);
  const auto output = initializer.forward(input);
  comparison.compare("initializer/output", output, archive.tensor("initializer/output"),
                     Policy::Value);
  output.square().sum().backward();
  comparison.compare("initializer/input_gradient", input.grad(),
                     archive.tensor("initializer/input_gradient"), Policy::Derivative);
  rf::TensorMap actual, expected;
  for (const auto& parameter : initializer.named_parameters()) {
    actual.emplace(parameter.key(), parameter.value().grad());
    expected.emplace(parameter.key(), archive.tensor("initializer/gradient/" + parameter.key()));
  }
  comparison.derivatives("initializer/gradient/", actual, expected);
  namespace data = mmltk::backend::data;
  for (const auto visibility :
       {data::catalog::KeypointVisibility::Unannotated, data::catalog::KeypointVisibility::Occluded,
        data::catalog::KeypointVisibility::Visible}) {
    std::array<data::PackedKeypoint, 3> targets{};
    std::array<float, 6> predictions{};
    for (std::size_t joint = 0; joint < 3; ++joint) {
      targets[joint].x = static_cast<float>(20 + 3 * joint);
      targets[joint].y = static_cast<float>(30 + joint);
      targets[joint].visibility = visibility;
      predictions[joint * 2] = static_cast<float>(21 + 3 * joint);
      predictions[joint * 2 + 1] = static_cast<float>(32 + joint);
    }
    const rf::KeypointPredictionView view{predictions.data(), 6, 3};
    const auto oks = rf::keypoint_oks(view, 0, targets, std::array<double, 3>{.05, .08, .1},
                                      {10, 10, 60, 70}, 3000, {1, 1});
    comparison.compare("oks/" + std::to_string(static_cast<int>(visibility)),
                       torch::tensor({{oks}}, torch::kFloat64),
                       archive.tensor("oks/" + std::to_string(static_cast<int>(visibility))),
                       Policy::Value);
  }
  const auto precision = archive.tensor("covariance/input").reshape({3});
  rf::PredictedKeypoint point;
  std::copy_n(precision.data_ptr<float>(), 3, point.precision_cholesky.begin());
  const auto covariance = rf::keypoint_covariance(rf::map_prediction_keypoint(point, 400, 200));
  comparison.compare("covariance/pixels",
                     torch::tensor({covariance[0], covariance[1], covariance[1], covariance[2]})
                         .reshape({1, 1, 2, 2}),
                     archive.tensor("covariance/output"), Policy::Value);
}
#endif
