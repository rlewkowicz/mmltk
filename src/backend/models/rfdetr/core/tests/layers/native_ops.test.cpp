#include "backend/ml/torch/tests/catch_support.h"
#include "common/system/tests/numa_topology_test_support.h"
#include <torch/utils.h>
#include "execution_precision.h"
#include <torch/nn/functional/vision.h>
#include <ATen/cuda/CUDAContext.h>
#include <ATen/ops/argsort.h>
#include <bit>
#include "backend/ml/runtime/analysis_storage.h"
#include <ATen/CPUGeneratorImpl.h>
#include "detection/detail/detection_sampling.h"
#include "training_fixture.h"
// RF-DETR core operation coverage.
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <catch2/generators/catch_generators.hpp>
#include <c10/cuda/CUDAGuard.h>
#include <c10/cuda/CUDAStream.h>
#include <unistd.h>
#include "detection_ops.h"
#include "detection_types.h"
#include "keypoints/keypoint_head.h"
#include "keypoint_layout.h"
#include "backend/ml/cuda/torch_autocast_scope.h"
#include "backend/ml/torch/tests/tensor_fixture.h"
#include "matching/lsap_scratch.h"
using mmltk::common::math::RectangularLsApStatus;
using mmltk::common::math::solve_rectangular_linear_sum_assignment;
#include "keypoints/keypoint_ops.h"
#include "matching/detr_matcher_cuda.h"
#include <catch2/catch_approx.hpp>
#include <catch2/matchers/catch_matchers.hpp>
#include "matching/matcher_workspace.h"
#include "common/system/execution_policy.h"
#include "common/system/numa_memory.h"
#include "common/system/numa_topology.h"
#include "backend/models/rfdetr/contract/model_config.h"
#include "backend/models/rfdetr/contract/preset_catalog.h"
#include "model_config_fixture.h"
#include "postprocess.h"
#include "evaluation.h"
#include "model.h"
#include <torch/types.h>
#include <torch/serialize.h>
#include "test_support/gpu/cuda_test_utils.hpp"
#include "test_support/async/async_test_utils.hpp"
#include "test_support/gpu/cuda_test_gate.h"
#include "frameworks/gpu/tests/device_execution_fixture.h"
#include "runtime.h"
using mmltk::backend::models::rfdetr::CriterionLayer;
using mmltk::backend::models::rfdetr::CriterionTerm;
#include "supervision/training_mask_ops_cuda.h"

namespace {
namespace rf = mmltk::backend::models::rfdetr;
namespace catalog = mmltk::backend::data::catalog;
namespace tensor_fixture = mmltk::backend::ml::testsupport;
namespace test = mmltk::testsupport;
namespace sys = mmltk::common::system;
using Packet = rf::KeypointPredictionPacket;
constexpr char kNativeOpsTags[] = "[model][rfdetr][native_ops]";
using namespace torch::indexing;
namespace F = torch::nn::functional;

template <typename T>
[[nodiscard]] T& require_optional_ref(std::optional<T>& value, const std::string_view message) {
  if (!value.has_value())
    throw std::runtime_error(std::string(message));
  return *value;
}

TEST_CASE("Explicit RF-DETR precision preserves the requested CUDA type",
          "[rfdetr][precision][gpu]") {
  MMLTK_SKIP_IF_NO_CUDA();
  const auto major = at::cuda::getDeviceProperties(0)->major;
  for (const auto precision : {rf::ComputePrecision::Float32, rf::ComputePrecision::Float16,
                               rf::ComputePrecision::BFloat16}) {
    if (!rf::precision_supported(precision, major)) {
      CHECK_THROWS(rf::resolve_cuda_precision(precision, 0));
      continue;
    }
    const auto expected = precision == rf::ComputePrecision::Float32   ? at::kFloat
                          : precision == rf::ComputePrecision::Float16 ? at::kHalf
                                                                       : at::kBFloat16;
    CHECK(rf::resolve_cuda_precision(precision, 0) == expected);
  }
  CHECK_THROWS(rf::resolve_cuda_precision(static_cast<rf::ComputePrecision>(255), 0));
}

TEST_CASE("Cardinality measures computed sigmoid confidence and actual target counts",
          "[model][rfdetr][criterion]") {
  using mmltk::backend::models::rfdetr::cardinality_error;
  for (const auto dtype : {torch::kFloat32, torch::kFloat16, torch::kBFloat16}) {
    const auto options = torch::TensorOptions().dtype(dtype);
    // The last slot contributes to this diagnostic, independently of semantic layout.
    auto logits = torch::tensor(
        {{{0.F, 0.F}, {-2.F, -1.F}, {-1.F, 2.F}}, {{1.F, -1.F}, {-1.F, 1.F}, {-1.F, -1.F}}},
        options);
    auto counts = torch::tensor({0, 4}, torch::kInt64);
    CHECK(cardinality_error(logits, counts).item<float>() == 1.5F);
    CHECK(cardinality_error(torch::zeros({1, 300, 2}, options), torch::tensor({404}, torch::kInt64))
              .item<float>() == 404.F);
    CHECK(cardinality_error(torch::ones({1, 300, 2}, options), torch::tensor({404}, torch::kInt64))
              .item<float>() == 104.F);
    CHECK(cardinality_error(torch::empty({1, 0, 2}, options), torch::tensor({0}, torch::kInt64))
              .item<float>() == 0.F);
    // All three dtypes round this computed sigmoid to exactly 0.5.
    CHECK(cardinality_error(torch::full({1, 1, 2}, 1.0e-9F, options),
                            torch::tensor({0}, torch::kInt64))
              .item<float>() == 0.F);
  }
  auto differentiable = torch::ones({1, 1, 2}, torch::TensorOptions().requires_grad(true));
  CHECK_FALSE(cardinality_error(differentiable, torch::tensor({0}, torch::kInt64)).requires_grad());
}

rf::PackedTargetMasks pack_dense_masks(const torch::Tensor& dense_masks) {
  const auto dense = dense_masks.to(torch::kCPU, torch::kFloat32).contiguous();
  const int64_t height = dense.size(1);
  const int64_t width = dense.size(2);
  const int64_t words_per_mask = std::max<int64_t>(1, (height * width + 63) / 64);
  auto bits =
      torch::zeros({dense.size(0), words_per_mask}, torch::TensorOptions().dtype(torch::kInt64));
  auto dense_a = dense.accessor<float, 3>();
  auto* bits_ptr = reinterpret_cast<uint64_t*>(bits.data_ptr<int64_t>());
  for (int64_t mask_index = 0; mask_index < dense.size(0); ++mask_index) {
    auto* mask_words = bits_ptr + mask_index * words_per_mask;
    for (int64_t y = 0; y < height; ++y) {
      for (int64_t x = 0; x < width; ++x) {
        if (dense_a[mask_index][y][x] <= 0.0f) {
          continue;
        }
        const int64_t pixel_index = y * width + x;
        mask_words[pixel_index >> 6] |= uint64_t{1} << (pixel_index & 63);
      }
    }
  }
  return rf::PackedTargetMasks{bits, height, width};
}

// Multi-image matcher cases supply their own counts and offsets.
rf::PreparedTargets make_image_targets(const torch::Tensor& boxes, const torch::Tensor& labels,
                                       const torch::Tensor& area, int64_t batch = 1) {
  const int64_t instance_count = labels.size(0);
  rf::PreparedTargets targets;
  targets.batch_size = static_cast<std::size_t>(batch);
  targets.all_image_ids = torch::arange(1, batch + 1, torch::kInt64);
  targets.orig_sizes = torch::full({batch, 2}, 100, torch::kInt64);
  targets.nested_mask = torch::zeros({batch, 100, 100}, torch::kBool);
  targets.all_boxes = boxes.clone();
  targets.all_labels = labels.clone();
  targets.all_area = area.clone();
  targets.all_iscrowd = torch::zeros({instance_count}, torch::kInt64);
  targets.offsets = {0};
  targets.counts = {instance_count};
  return targets;
}

rf::PreparedTargets make_targets() {
  return make_image_targets(
      torch::tensor({{0.5f, 0.5f, 0.2f, 0.2f}}, torch::TensorOptions().dtype(torch::kFloat32)),
      torch::tensor({1}, torch::TensorOptions().dtype(torch::kInt64)),
      torch::tensor({400.0f}, torch::TensorOptions().dtype(torch::kFloat32)));
}

rf::PreparedTargets make_multi_targets() {
  return make_image_targets(
      torch::tensor({{0.5f, 0.5f, 0.2f, 0.2f}, {0.2f, 0.2f, 0.1f, 0.12f}},
                    torch::TensorOptions().dtype(torch::kFloat32)),
      torch::tensor({1, 2}, torch::TensorOptions().dtype(torch::kInt64)),
      torch::tensor({400.0f, 120.0f}, torch::TensorOptions().dtype(torch::kFloat32)));
}

rf::DetectionConfig make_config() {
  rf::DetectionConfig config;
  config.num_classes = 3;
  config.group_detr = 1;
  config.dec_layers = 3;
  config.num_select = 2;
  config.world_size = 1;
  config.aux_loss = true;
  config.two_stage = true;
  config.focal_alpha = 0.25;
  config.cls_loss_coef = 1.0;
  config.bbox_loss_coef = 5.0;
  config.giou_loss_coef = 2.0;
  config.set_cost_class = 2.0;
  config.set_cost_bbox = 5.0;
  config.set_cost_giou = 2.0;
  rf::populate_default_detection_weights(config);
  return config;
}

// Populates `layer` with the canonical two-query logits/boxes used across these tests.
template <typename OutputLayerT>
void fill_main_layer(OutputLayerT& layer) {
  layer.pred_logits = torch::tensor({{{-5.0f, 8.0f, -5.0f}, {6.0f, -5.0f, -5.0f}}},
                                    torch::TensorOptions().dtype(torch::kFloat32));
  layer.pred_boxes = torch::tensor({{{0.5f, 0.5f, 0.2f, 0.2f}, {0.1f, 0.1f, 0.1f, 0.1f}}},
                                   torch::TensorOptions().dtype(torch::kFloat32));
}

rf::ModelOutputs make_outputs() {
  rf::ModelOutputs outputs;
  fill_main_layer(outputs.main);
  outputs.aux_outputs.push_back(outputs.main);
  outputs.aux_outputs.push_back(outputs.main);
  outputs.enc_outputs = outputs.main;
  return outputs;
}

rf::ModelOutputs make_distinct_layer_outputs() {
  auto outputs = make_outputs();
  outputs.aux_outputs[0].pred_logits = outputs.aux_outputs[0].pred_logits.add(0.3f);
  outputs.aux_outputs[0].pred_boxes = outputs.aux_outputs[0].pred_boxes.add(0.01f);
  outputs.aux_outputs[1].pred_logits = outputs.aux_outputs[1].pred_logits.sub(0.4f);
  outputs.aux_outputs[1].pred_boxes = outputs.aux_outputs[1].pred_boxes.sub(0.02f);
  auto& enc_outputs = require_optional_ref(outputs.enc_outputs,
                                           "expected encoder outputs in distinct layer outputs");
  enc_outputs.pred_logits = enc_outputs.pred_logits.add(0.1f);
  enc_outputs.pred_boxes = enc_outputs.pred_boxes.add(0.015f);
  return outputs;
}

rf::ModelOutputs make_multi_match_outputs() {
  rf::ModelOutputs outputs;
  outputs.main.pred_logits =
      torch::tensor({{{-5.0f, 8.0f, -5.0f}, {-5.0f, -5.0f, 8.0f}, {7.0f, -5.0f, -5.0f}}},
                    torch::TensorOptions().dtype(torch::kFloat32));
  outputs.main.pred_boxes = torch::tensor(
      {{{0.52f, 0.48f, 0.22f, 0.18f}, {0.18f, 0.22f, 0.12f, 0.08f}, {0.9f, 0.9f, 0.05f, 0.05f}}},
      torch::TensorOptions().dtype(torch::kFloat32));
  return outputs;
}

rf::ModelOutputs make_mask_outputs(int64_t height, int64_t width) {
  auto outputs = make_outputs();
  outputs.aux_outputs.clear();
  outputs.enc_outputs.reset();
  outputs.main.pred_masks =
      torch::zeros({1, 2, height, width}, torch::TensorOptions().dtype(torch::kFloat32));
  auto& pred_masks = outputs.main.pred_masks.value();
  pred_masks.index_put_({0, 0, Slice(), Slice()}, 0.4f);
  pred_masks.index_put_({0, 1, Slice(), Slice()}, -0.3f);
  return outputs;
}

std::array<float, 4> cxcywh_to_xyxy(const std::array<float, 4>& box) {
  return {
    box[0] - 0.5f * box[2],
    box[1] - 0.5f * box[3],
    box[0] + 0.5f * box[2],
    box[1] + 0.5f * box[3],
  };
}

float clamped_area(const float x1, const float y1, const float x2, const float y2) {
  return std::max(0.0f, x2 - x1) * std::max(0.0f, y2 - y1);
}

float aligned_giou(const std::array<float, 4>& lhs_cxcywh, const std::array<float, 4>& rhs_cxcywh) {
  const auto lhs = cxcywh_to_xyxy(lhs_cxcywh);
  const auto rhs = cxcywh_to_xyxy(rhs_cxcywh);
  const float inter = clamped_area(std::max(lhs[0], rhs[0]), std::max(lhs[1], rhs[1]),
                                   std::min(lhs[2], rhs[2]), std::min(lhs[3], rhs[3]));
  const float lhs_area = clamped_area(lhs[0], lhs[1], lhs[2], lhs[3]);
  const float rhs_area = clamped_area(rhs[0], rhs[1], rhs[2], rhs[3]);
  const float uni = lhs_area + rhs_area - inter;
  const float iou = inter / uni;
  const float enc_area = clamped_area(std::min(lhs[0], rhs[0]), std::min(lhs[1], rhs[1]),
                                      std::max(lhs[2], rhs[2]), std::max(lhs[3], rhs[3]));
  return iou - (enc_area - uni) / enc_area;
}

// Requires exactly one image with `match_count` matched query/target rows.
template <typename MatcherIndices>
void assert_single_image_match_count(const MatcherIndices& indices, const int64_t match_count) {
  REQUIRE(indices.size() == 1);
  REQUIRE(indices[0].first.size(0) == match_count);
  REQUIRE(indices[0].second.size(0) == match_count);
}

// Requires exactly one image whose single match pairs query 0 with target 0.
template <typename MatcherIndices>
void assert_single_trivial_match(const MatcherIndices& indices) {
  assert_single_image_match_count(indices, 1);
  REQUIRE(indices[0].first.template item<int64_t>() == 0);
  REQUIRE(indices[0].second.template item<int64_t>() == 0);
}

// Single-image targets with a packed mask that sets the given (y, x) cells of a height x width grid.
rf::PreparedTargets make_packed_mask_targets(
    const int64_t height, const int64_t width,
    const std::initializer_list<std::pair<int64_t, int64_t>> cells) {
  auto targets = make_targets();
  auto target_masks =
      torch::zeros({1, height, width}, torch::TensorOptions().dtype(torch::kFloat32));
  for (const auto& [y, x] : cells) {
    target_masks.index_put_({0, y, x}, 1.0f);
  }
  targets.packed_masks = pack_dense_masks(target_masks);
  return targets;
}
template <class T>
concept BorrowsOrdinaryLayers = requires { std::declval<T>().ordinary_layers(); };

auto make_mask_loss_config(const int mask_point_sample_ratio = 4) {
  auto config = make_config();
  config.include_masks = true;
  config.aux_loss = false;
  config.two_stage = false;
  config.mask_point_sample_ratio = mask_point_sample_ratio;
  rf::populate_default_detection_weights(config);
  return config;
}

constexpr std::array<std::pair<int64_t, int64_t>, 5> postprocess_geometries{{
  {80, 160},
  {80, 160},
  {96, 40},
  {32, 224},
  {80, 160},
}};
using GeometrySelections = std::array<rf::PostprocessedSelection, postprocess_geometries.size()>;

GeometrySelections select_postprocess_geometries(torch::Device device) {
  const auto options = torch::TensorOptions().dtype(torch::kFloat32).device(device);
  rf::OutputTensors outputs;
  outputs.pred_logits = torch::tensor({{{0.F, 2.F}, {4.F, -2.F}}}, options);
  outputs.pred_boxes =
      torch::tensor({{{0.5F, 0.5F, 0.5F, 0.25F}, {0.75F, 0.25F, 0.25F, 0.5F}}}, options);
  GeometrySelections selections;
  for (std::size_t index = 0; index < postprocess_geometries.size(); ++index) {
    const auto [height, width] = postprocess_geometries[index];
    selections[index] = rf::select_output_batch_fixed_size(outputs, height, width, 3);
  }
  return selections;
}

void require_postprocess_geometries(const GeometrySelections& selections) {
  const auto expected_scores =
      torch::tensor({{1.F / (1.F + std::exp(-4.F)), 1.F / (1.F + std::exp(-2.F)), 0.5F}});
  const auto expected_labels =
      torch::tensor({{0, 1, 0}}, torch::TensorOptions().dtype(torch::kInt64));
  const auto expected_queries =
      torch::tensor({{1, 0, 0}}, torch::TensorOptions().dtype(torch::kInt64));
  // Check every retained result only after all replacements have been submitted.
  for (std::size_t index = 0; index < postprocess_geometries.size(); ++index) {
    const auto [height, width] = postprocess_geometries[index];
    const auto h = static_cast<float>(height);
    const auto w = static_cast<float>(width);
    const auto expected_boxes = torch::tensor({{{0.625F * w, 0.F, 0.875F * w, 0.5F * h},
                                                {0.25F * w, 0.375F * h, 0.75F * w, 0.625F * h},
                                                {0.25F * w, 0.375F * h, 0.75F * w, 0.625F * h}}});
    const auto& selected = selections[index];
    CHECK(torch::equal(selected.boxes.cpu(), expected_boxes));
    CHECK(torch::allclose(selected.scores.cpu(), expected_scores));
    CHECK(torch::equal(selected.labels.cpu(), expected_labels));
    CHECK(torch::equal(selected.query_indices.cpu(), expected_queries));
    CHECK_FALSE(selected.mask_logits.has_value());
  }
}

void require_postprocess_batch_views(const rf::OutputLayer& first) {
  using Projection = rf::RfdetrOutputProjection;
  using Slice = Projection::BatchSlice;
  const auto offsets = torch::arange(3, first.pred_logits.options()).view({3, 1, 1});
  rf::OutputLayer batch;
  batch.pred_logits = first.pred_logits + offsets;
  batch.pred_boxes = first.pred_boxes + offsets * .05F;
  auto segmentation = batch;
  segmentation.pred_masks = offsets.to(torch::kFloat16).unsqueeze(-1).expand({3, 2, 2, 2});
  auto pose = batch;
  const std::array<std::uint16_t, 2> counts{1, 2};
  pose.pred_keypoints =
      offsets.unsqueeze(-1).expand({3, 2, rf::KeypointTensorLayout(counts).padded_count(),
                                    static_cast<std::int64_t>(rf::KeypointPredictionPacket::size)});
  for (const auto slice :
       std::array<std::optional<Slice>, 3>{std::nullopt, Slice{1, 1}, Slice{0, 2}}) {
    const auto check_view = [&](const torch::Tensor& projected, const torch::Tensor& source) {
      REQUIRE(source.size(0) == 3);
      CHECK(projected.scalar_type() == source.scalar_type());
      CHECK(projected.device() == source.device());
      if (slice) {
        CHECK(projected.is_alias_of(source));
        CHECK(projected.equal(source.slice(0, slice->start, slice->start + slice->count)));
      } else {
        CHECK(projected.is_same(source));
      }
    };
    const auto masks = Projection::batch_view(segmentation, slice, true, {});
    check_view(masks.pred_logits, segmentation.pred_logits);
    check_view(masks.pred_boxes, segmentation.pred_boxes);
    REQUIRE(masks.pred_masks);
    check_view(*masks.pred_masks, *segmentation.pred_masks);
    CHECK_FALSE(masks.pred_keypoints);
    CHECK_FALSE(Projection::batch_view(segmentation, slice, false, {}).pred_masks);
    const auto joints = Projection::batch_view(pose, slice, false, counts);
    REQUIRE(joints.pred_keypoints);
    check_view(*joints.pred_keypoints, *pose.pred_keypoints);
    CHECK(joints.keypoints_per_class.data() == counts.data());
    CHECK(joints.keypoints_per_class.size() == counts.size());
    const auto selected = rf::select_output_batch_fixed_size(joints, 100, 100, 2);
    REQUIRE(selected.keypoints);
    CHECK(selected.keypoint_counts[0].equal(torch::tensor({2, 1}, torch::kInt32)));
  }
  const auto missing_masks = Projection::batch_view(batch, Slice{1, 1}, true, {});
  REQUIRE_THROWS_WITH(rf::select_output_batch_fixed_size(missing_masks, 100, 100, 2, true),
                      "RF-DETR requested masks are absent");
  batch.pred_boxes = torch::cat({batch.pred_boxes, first.pred_boxes});
  const auto malformed = Projection::batch_view(batch, std::nullopt, false, {});
  REQUIRE_THROWS_WITH(rf::postprocess_output_batch_fixed_size(malformed, 100, 100, 2),
                      "invalid RF-DETR postprocessing shapes or selection limit");
}

TEST_CASE("test_weights_population", kNativeOpsTags) {
  const auto config = make_config();
  REQUIRE(config.weights.size() == 12);
  REQUIRE((config.weights[0].key == rf::CriterionKey{CriterionTerm::classification}));
  REQUIRE((config.weights[3].key ==
           rf::CriterionKey{CriterionTerm::classification, CriterionLayer::auxiliary(0)}));
  REQUIRE((config.weights[6].key ==
           rf::CriterionKey{CriterionTerm::classification, CriterionLayer::auxiliary(1)}));
  REQUIRE((config.weights[9].key ==
           rf::CriterionKey{CriterionTerm::classification, CriterionLayer::encoder()}));
  rf::NativeRfDetrConfig native;
  native.cls_loss_coef = 1;
  native.bbox_loss_coef = 2;
  native.giou_loss_coef = 3;
  native.mask_ce_loss_coef = 4;
  native.mask_dice_loss_coef = 5;
  native.keypoint_l1_loss_coef = 6;
  native.keypoint_findable_loss_coef = 7;
  native.keypoint_visible_loss_coef = 8;
  native.keypoint_nll_loss_coef = 9;
  native.num_classes = 7;
  native.dec_layers = 3;
  native.group_detr = 4;
  native.aux_loss = true;
  native.keypoints_per_class = {2, 0, 1};
  native.task = rf::ModelTask::Segmentation;
  native.use_varifocal_loss = true;
  native.set_cost_class = 0.125;
  native.mask_point_sample_ratio = 37;
  auto all = rf::DetectionConfig::from_model(native, -1, rf::CompilationMode::kSelective);
  REQUIRE(all.world_size == 1);
  REQUIRE(all.num_classes == 7);
  REQUIRE(all.group_detr == 4);
  REQUIRE(all.include_masks);
  REQUIRE(all.use_jit_traced_loss_ops);
  REQUIRE(all.use_varifocal_loss);
  REQUIRE(all.set_cost_class == 0.125);
  REQUIRE(all.mask_point_sample_ratio == 37);
  native.task = rf::ModelTask::Detection;
  native.keypoints_per_class.clear();
  native.dec_layers = 0;
  const auto encoder = rf::DetectionConfig::from_model(native, 5, rf::CompilationMode::kFullTrace);
  REQUIRE(encoder.world_size == 5);
  REQUIRE_FALSE(encoder.use_jit_traced_loss_ops);
  REQUIRE_FALSE(encoder.include_masks);
  REQUIRE(encoder.weights.size() == 3);
  // Independent upstream spelling and coefficient order, including the L1 alias.
  const std::array names{"loss_ce",
                         "loss_bbox",
                         "loss_giou",
                         "loss_mask_ce",
                         "loss_mask_dice",
                         "loss_keypoints_l1",
                         "loss_keypoints_findable",
                         "loss_keypoints_visible",
                         "loss_keypoints_nll"};
  const std::array suffixes{"", "_0", "_1", "_enc"};
  REQUIRE(all.weights.size() == names.size() * suffixes.size());
  for (std::size_t layer = 0; layer < suffixes.size(); ++layer)
    for (std::size_t term = 0; term < names.size(); ++term) {
      const auto& weight = all.weights[layer * names.size() + term];
      CHECK(rf::criterion_external_name(weight.key) == std::string(names[term]) + suffixes[layer]);
      CHECK(weight.coefficient == static_cast<double>(term + 1));
    }
  all.aux_loss = false;
  rf::populate_default_detection_weights(all);
  REQUIRE(all.weights.size() == 2 * names.size());
  CHECK(all.weights.back().key.layer == CriterionLayer::encoder());
  all.dec_layers = 0;
  rf::populate_default_detection_weights(all);
  REQUIRE(all.weights.size() == names.size());
  for (const auto& weight : all.weights)
    CHECK(weight.key.layer.kind() == CriterionLayer::Kind::Main);
}
}  // namespace

TEST_CASE("Typed criterion weights retain custom addition order absent terms and graph custody",
          "[rfdetr][criterion]") {
  for (const auto& device : tensor_fixture::available_devices()) {
    const auto options = torch::TensorOptions().device(device).dtype(torch::kFloat32);
    auto leaves = torch::tensor({1.0e20F, -1.0e20F, 3.F, 7.F}, options).set_requires_grad(true);
    rf::CriterionResult terms;
    terms.main[CriterionTerm::classification] = leaves[0];
    terms.main[CriterionTerm::l1] = leaves[1];
    terms.main[CriterionTerm::giou] = leaves[2];
    terms.main[CriterionTerm::keypoint_l1] = leaves[3];
    terms.main[CriterionTerm::class_error] = torch::full({}, 99., options);
    terms.auxiliary.resize(1);
    terms.auxiliary[0][CriterionTerm::giou] = leaves[2] * 2;
    terms.encoder.emplace()[CriterionTerm::keypoint_l1] = leaves[3] * 3;
    rf::DetectionConfig config;
    config.weights = {{{CriterionTerm::classification}, 1.},
                      {{CriterionTerm::mask_ce}, 1000.},
                      {{CriterionTerm::l1}, 1.},
                      {{CriterionTerm::giou}, 1.}};
    const auto ordered = rf::weighted_detection_loss(terms, config, device);
    CHECK(ordered.item<float>() == 3.F);
    std::swap(config.weights[2], config.weights[3]);
    CHECK(rf::weighted_detection_loss(terms, config, device).item<float>() == 0.F);
    config.weights = {{{CriterionTerm::keypoint_l1}, 2.},
                      {{CriterionTerm::giou, CriterionLayer::auxiliary(0)}, 3.},
                      {{CriterionTerm::classification, CriterionLayer::auxiliary(4)}, 1000.},
                      {{CriterionTerm::keypoint_l1, CriterionLayer::encoder()}, 4.},
                      {{CriterionTerm::keypoint_l1}, .5}};
    torch::Tensor auxiliary;
    const auto total = rf::weighted_detection_loss(terms, config, device, &auxiliary);
    CHECK(auxiliary.item<float>() == 102.F);
    CHECK(total.item<float>() == 119.5F);
    total.backward();
    REQUIRE(torch::equal(leaves.grad(), torch::tensor({0.F, 0.F, 6.F, 14.5F}, options)));
    CHECK_FALSE(terms.contains({CriterionTerm::mask_ce}));
    CHECK_FALSE(terms.contains({CriterionTerm::classification, CriterionLayer::auxiliary(4)}));
    REQUIRE_THROWS_AS(terms.at({CriterionTerm::mask_ce}), std::out_of_range);
    config.weights = {{{CriterionTerm::mask_ce}, 1.},
                      {{CriterionTerm::classification, CriterionLayer::auxiliary(4)}, 1.}};
    REQUIRE_THROWS_WITH(rf::weighted_detection_loss(terms, config, device),
                        "native RF-DETR criterion returned no weighted losses");
    config.weights.clear();
    REQUIRE_THROWS_WITH(rf::weighted_detection_loss(terms, config, device),
                        "native RF-DETR criterion returned no weighted losses");
    config.weights = {{{CriterionTerm::giou}, 0.}};
    const auto zero = rf::weighted_detection_loss(terms, config, device);
    CHECK(zero.item<float>() == 0.F);
    CHECK(zero.requires_grad());
  }
}

namespace {
TEST_CASE("test_matcher_and_losses", kNativeOpsTags) {
  const auto config = make_config();
  const auto outputs = make_outputs();
  const auto targets = make_targets();
  const auto indices = rf::matcher_indices(outputs, targets, config, true);
  assert_single_trivial_match(indices);
  const auto loss_dict = rf::detection_loss_terms(outputs, targets, config, true, false);
  REQUIRE(loss_dict.contains({CriterionTerm::classification}));
  REQUIRE(loss_dict.contains({CriterionTerm::l1}));
  REQUIRE(loss_dict.contains({CriterionTerm::giou}));
  REQUIRE(loss_dict.contains({CriterionTerm::cardinality_error}));
  REQUIRE(loss_dict.contains({CriterionTerm::classification, CriterionLayer::auxiliary(0)}));
  REQUIRE(loss_dict.contains({CriterionTerm::classification, CriterionLayer::auxiliary(1)}));
  REQUIRE(loss_dict.contains({CriterionTerm::classification, CriterionLayer::encoder()}));
  // CLEANUP-IGNORE: Independent criterion configurations verify finite aggregate losses before distinct expectations for included terms.
  const auto weighted = rf::weighted_detection_loss(loss_dict, config, torch::Device(torch::kCPU));
  REQUIRE(torch::isfinite(weighted).item<bool>());
  REQUIRE(weighted.item<float>() > 0.0f);
}

TEST_CASE("test_batched_matcher_transfer_matches_single_layer_losses", kNativeOpsTags) {
  const auto config = make_config();
  const auto targets = make_targets();
  auto outputs = make_distinct_layer_outputs();
  using Outputs = decltype(outputs);
  static_assert(BorrowsOrdinaryLayers<Outputs&> && BorrowsOrdinaryLayers<const Outputs&>);
  static_assert(!BorrowsOrdinaryLayers<Outputs&&> && !BorrowsOrdinaryLayers<const Outputs&&>);
  REQUIRE(outputs.aux_outputs.size() == 2);
  auto& enc_outputs = require_optional_ref(
      outputs.enc_outputs, "expected encoder outputs in batched matcher transfer test");
  outputs.denoising.emplace().aux_outputs.resize(1);
  REQUIRE(std::ranges::equal(
      outputs.ordinary_layers(),
      std::array{&outputs.main, &outputs.aux_outputs[0], &outputs.aux_outputs[1], &enc_outputs}));
  outputs.denoising.reset();
  enc_outputs.pred_logits = enc_outputs.pred_logits.narrow(1, 0, 1).clone();
  enc_outputs.pred_boxes = enc_outputs.pred_boxes.narrow(1, 0, 1).clone();
  const auto combined = rf::detection_loss_terms(outputs, targets, config, true, false);
  rf::DetectionConfig single_config = config;
  single_config.aux_loss = false;
  single_config.two_stage = false;
  rf::populate_default_detection_weights(single_config);
  auto main_only = outputs;
  main_only.aux_outputs.clear();
  REQUIRE(main_only.enc_outputs.has_value());
  REQUIRE(std::ranges::equal(std::as_const(main_only).ordinary_layers(),
                             std::array{&main_only.main, &*main_only.enc_outputs}));
  main_only.enc_outputs.reset();
  REQUIRE(std::ranges::equal(main_only.ordinary_layers(), std::array{&main_only.main}));
  const auto main_loss = rf::detection_loss_terms(main_only, targets, single_config, true, false);
  REQUIRE(torch::allclose(combined.at({CriterionTerm::classification}),
                          main_loss.at({CriterionTerm::classification}), 1.0e-6, 1.0e-6));
  REQUIRE(torch::allclose(combined.at({CriterionTerm::l1}), main_loss.at({CriterionTerm::l1}),
                          1.0e-6, 1.0e-6));
  REQUIRE(torch::allclose(combined.at({CriterionTerm::giou}), main_loss.at({CriterionTerm::giou}),
                          1.0e-6, 1.0e-6));
  for (size_t aux_index = 0; aux_index < outputs.aux_outputs.size(); ++aux_index) {
    rf::ModelOutputs aux_only;
    aux_only.main = outputs.aux_outputs[aux_index];
    const auto aux_loss = rf::detection_loss_terms(aux_only, targets, single_config, true, false);
    const auto layer = CriterionLayer::auxiliary(aux_index);
    REQUIRE(torch::allclose(combined.at({CriterionTerm::classification, layer}),
                            aux_loss.at({CriterionTerm::classification}), 1.0e-6, 1.0e-6));
    REQUIRE(torch::allclose(combined.at({CriterionTerm::l1, layer}),
                            aux_loss.at({CriterionTerm::l1}), 1.0e-6, 1.0e-6));
    REQUIRE(torch::allclose(combined.at({CriterionTerm::giou, layer}),
                            aux_loss.at({CriterionTerm::giou}), 1.0e-6, 1.0e-6));
  }
  rf::ModelOutputs enc_only;
  enc_only.main = require_optional_ref(outputs.enc_outputs,
                                       "expected encoder outputs when building encoder-only loss");
  const auto enc_loss = rf::detection_loss_terms(enc_only, targets, single_config, true, false);
  REQUIRE(torch::allclose(combined.at({CriterionTerm::classification, CriterionLayer::encoder()}),
                          enc_loss.at({CriterionTerm::classification}), 1.0e-6, 1.0e-6));
  REQUIRE(torch::allclose(combined.at({CriterionTerm::l1, CriterionLayer::encoder()}),
                          enc_loss.at({CriterionTerm::l1}), 1.0e-6, 1.0e-6));
  REQUIRE(torch::allclose(combined.at({CriterionTerm::giou, CriterionLayer::encoder()}),
                          enc_loss.at({CriterionTerm::giou}), 1.0e-6, 1.0e-6));
}

TEST_CASE("test_multi_match_box_losses", kNativeOpsTags) {
  const auto config = make_config();
  const auto outputs = make_multi_match_outputs();
  const auto targets = make_multi_targets();
  const auto indices = rf::matcher_indices(outputs, targets, config, true);
  assert_single_image_match_count(indices, 2);
  const auto loss_dict = rf::detection_loss_terms(outputs, targets, config, true, false);
  REQUIRE(loss_dict.contains({CriterionTerm::l1}));
  REQUIRE(loss_dict.contains({CriterionTerm::giou}));
  const auto pred_boxes = outputs.main.pred_boxes.squeeze(0).cpu();
  const auto target_boxes = targets.all_boxes.cpu();
  const auto row_index = indices[0].first.cpu();
  const auto col_index = indices[0].second.cpu();
  float bbox_sum = 0.0f;
  float giou_sum = 0.0f;
  for (int64_t match = 0; match < row_index.size(0); ++match) {
    const auto row = row_index[match].item<int64_t>();
    const auto col = col_index[match].item<int64_t>();
    std::array<float, 4> src{};
    std::array<float, 4> tgt{};
    for (int axis = 0; axis < 4; ++axis) {
      src[static_cast<size_t>(axis)] = pred_boxes[row][axis].item<float>();
      tgt[static_cast<size_t>(axis)] = target_boxes[col][axis].item<float>();
      bbox_sum += std::fabs(src[static_cast<size_t>(axis)] - tgt[static_cast<size_t>(axis)]);
    }
    giou_sum += 1.0f - aligned_giou(src, tgt);
  }
  const float expected_bbox = bbox_sum / static_cast<float>(row_index.size(0));
  const float expected_giou = giou_sum / static_cast<float>(row_index.size(0));
  const auto actual_bbox = loss_dict.at({CriterionTerm::l1}).item<float>();
  const auto actual_giou = loss_dict.at({CriterionTerm::giou}).item<float>();
  REQUIRE(std::fabs(actual_bbox - expected_bbox) < 1.0e-5f);
  REQUIRE(std::fabs(actual_giou - expected_giou) < 1.0e-5f);
}

TEST_CASE("test_matcher_sanitizes_nonfinite_costs", kNativeOpsTags) {
  auto outputs = make_outputs();
  outputs.main.pred_boxes.index_put_({0, 0, 0}, std::numeric_limits<float>::quiet_NaN());
  const auto config = make_config();
  const auto targets = make_targets();
  const auto indices = rf::matcher_indices(outputs, targets, config, true);
  assert_single_image_match_count(indices, 1);
}

TEST_CASE("test_rectangular_matcher_layers_preserve_all_targets", kNativeOpsTags) {
  const int64_t target_count = GENERATE(2, 300, 404);
  const int64_t groups = GENERATE(1, 2);
  auto config = make_config();
  config.group_detr = static_cast<int>(groups);
  config.dec_layers = 2;
  rf::populate_default_detection_weights(config);
  const auto float_options = torch::TensorOptions().dtype(torch::kFloat32);
  const auto integer_options = float_options.dtype(torch::kInt64);
  auto targets = make_image_targets(torch::full({target_count + 1, 4}, 0.2F, float_options),
                                    torch::zeros({target_count + 1}, integer_options),
                                    torch::ones({target_count + 1}, float_options), 3);
  targets.resolved_query_count = 300;
  targets.counts = {0, target_count, 1};
  targets.offsets = {0, 0, target_count};
  CHECK(targets.image(0).boxes.sizes() == c10::IntArrayRef({0, 4}));
  CHECK(targets.image(1).labels.numel() == target_count);
  const auto last = targets.image(2);
  CHECK(last.boxes.data_ptr() == targets.all_boxes[target_count].data_ptr());
  CHECK(last.image_id.item<int64_t>() == 3);
  CHECK(last.orig_size.is_alias_of(targets.orig_sizes));
  CHECK(last.size.is_alias_of(last.orig_size));
  CHECK_FALSE(last.keypoints.defined());
  CHECK_THROWS_AS(targets.image(3), std::out_of_range);
  rf::ModelOutputs outputs;
  outputs.aux_outputs.resize(1);
  outputs.enc_outputs.emplace();
  const std::array layers{&outputs.main, &outputs.aux_outputs.front(), &*outputs.enc_outputs};
  const std::array<int64_t, 3> query_counts{300, 150, 600};
  std::vector<std::pair<torch::Tensor, torch::Tensor>> retained;
  for (size_t layer_index = 0; layer_index < layers.size(); ++layer_index) {
    auto& layer = *layers[layer_index];
    const int64_t queries = query_counts[layer_index];
    layer.pred_logits =
        torch::zeros({3, queries, config.num_classes}, float_options.requires_grad(true));
    layer.pred_boxes = torch::full({3, queries, 4}, 0.2F, float_options);
    layer.pred_boxes.index_put_({Slice(), Slice(), 0}, 0.3F);
    layer.pred_boxes.set_requires_grad(true);
    rf::ModelOutputs single;
    single.main = layer;
    const auto matches = rf::matcher_indices(single, targets, config, true);
    REQUIRE(matches.size() == 3);
    for (size_t image = 0; image < matches.size(); ++image) {
      const int64_t per_group = std::min(queries / groups, targets.counts[image]);
      REQUIRE(matches[image].first.numel() == per_group * groups);
      REQUIRE(matches[image].second.numel() == per_group * groups);
      // SciPy's constant-cost rectangular assignment selects the diagonal
      // in both orientations, then concatenates groups in query order.
      const auto diagonal = torch::arange(per_group, integer_options);
      for (int64_t group = 0; group < groups; ++group) {
        REQUIRE(torch::equal(matches[image].first.narrow(0, group * per_group, per_group),
                             diagonal + group * (queries / groups)));
        REQUIRE(
            torch::equal(matches[image].second.narrow(0, group * per_group, per_group), diagonal));
      }
    }
    if (layer_index == 0)
      retained = matches;
  }
  const auto losses = rf::detection_loss_terms(outputs, targets, config, true, false);
  const std::array term_layers{CriterionLayer{}, CriterionLayer::auxiliary(0),
                               CriterionLayer::encoder()};
  for (size_t layer_index = 0; layer_index < layers.size(); ++layer_index) {
    const auto matched = std::min(query_counts[layer_index] / groups, target_count) + 1;
    const float expected =
        0.1F * static_cast<float>(matched) / static_cast<float>(target_count + 1);
    REQUIRE(std::fabs(losses.at({CriterionTerm::l1, term_layers[layer_index]}).item<float>() -
                      expected) < 1.0e-5F);
  }
  const auto weighted = rf::weighted_detection_loss(losses, config, torch::Device(torch::kCPU));
  REQUIRE(torch::isfinite(weighted).item<bool>());
  weighted.backward();
  for (const auto* layer : layers) {
    REQUIRE(torch::isfinite(layer->pred_logits.grad()).all().item<bool>());
    REQUIRE(torch::isfinite(layer->pred_boxes.grad()).all().item<bool>());
  }
  const auto retained_count = std::min<int64_t>(300 / groups, target_count);
  REQUIRE(torch::equal(retained[1].second,
                       torch::arange(retained_count, integer_options).repeat({groups})));
  REQUIRE(targets.all_labels.numel() == target_count + 1);
  REQUIRE(targets.counts[1] == target_count);
  if (target_count == 404) {
    auto selected = outputs;
    selected.main.pred_logits = outputs.main.pred_logits.detach().clone();
    selected.main.pred_logits.index_put_({1, 0, 1}, 10.0F);
    targets.all_labels.index_put_({403}, 1);
    const auto last_target = rf::matcher_indices(selected, targets, config, true);
    REQUIRE(last_target[1].second.eq(403).any().item<bool>());
  }
  config.group_detr = 7;
  REQUIRE_THROWS(rf::matcher_indices(outputs, targets, config, true));
}

TEST_CASE("test_cpu_mask_loss_uses_upstream_keys", kNativeOpsTags) {
  constexpr int64_t kHeight = 4;
  constexpr int64_t kWidth = 4;
  auto targets = make_packed_mask_targets(kHeight, kWidth, {{1, 1}, {1, 2}, {2, 1}, {2, 2}});
  auto config = make_mask_loss_config();
  auto outputs = make_mask_outputs(kHeight, kWidth);
  const auto loss_dict = rf::detection_loss_terms(outputs, targets, config, true, false);
  REQUIRE(loss_dict.contains({CriterionTerm::mask_ce}));
  REQUIRE(loss_dict.contains({CriterionTerm::mask_dice}));
  REQUIRE_FALSE(rf::testsupport::oracle_criterion_tensors(loss_dict).contains("loss_dice"));
  // CLEANUP-IGNORE: Independent criterion configurations verify finite aggregate losses before distinct expectations for included terms.
  const auto weighted = rf::weighted_detection_loss(loss_dict, config, torch::Device(torch::kCPU));
  REQUIRE(torch::isfinite(weighted).item<bool>());
}

TEST_CASE("test_sparse_mask_loss_matches_dense_reference", kNativeOpsTags) {
  constexpr int64_t kHeight = 8;
  constexpr int64_t kWidth = 8;
  constexpr int64_t kChannels = 2;
  auto targets =
      make_packed_mask_targets(kHeight, kWidth, {{2, 2}, {2, 3}, {2, 4}, {3, 2}, {3, 3}, {3, 4}});
  auto config = make_mask_loss_config();
  auto spatial_features = torch::linspace(0.05f, 1.28f, kChannels * kHeight * kWidth,
                                          torch::TensorOptions().dtype(torch::kFloat32))
                              .view({1, kChannels, kHeight, kWidth});
  auto query_features = torch::tensor({{{0.35f, -0.15f}, {-0.2f, 0.4f}}},
                                      torch::TensorOptions().dtype(torch::kFloat32));
  auto bias = torch::tensor({0.05f}, torch::TensorOptions().dtype(torch::kFloat32));
  auto dense_masks = torch::einsum("bchw,bnc->bnhw", {spatial_features, query_features}).add(bias);
  rf::ModelOutputs dense_outputs;
  fill_main_layer(dense_outputs.main);
  dense_outputs.main.pred_masks = dense_masks;
  rf::ModelOutputs sparse_outputs;
  sparse_outputs.main.pred_logits = dense_outputs.main.pred_logits.clone();
  sparse_outputs.main.pred_boxes = dense_outputs.main.pred_boxes.clone();
  sparse_outputs.main.sparse_pred_masks = rf::SparsePredMasks{
    spatial_features,
    query_features,
    bias,
  };
  torch::manual_seed(1234);
  const auto dense_loss = rf::detection_loss_terms(dense_outputs, targets, config, true, false);
  torch::manual_seed(1234);
  const auto sparse_loss = rf::detection_loss_terms(sparse_outputs, targets, config, true, false);
  REQUIRE(torch::allclose(dense_loss.at({CriterionTerm::mask_ce}),
                          sparse_loss.at({CriterionTerm::mask_ce}), 1.0e-5, 1.0e-5));
  REQUIRE(torch::allclose(dense_loss.at({CriterionTerm::mask_dice}),
                          sparse_loss.at({CriterionTerm::mask_dice}), 1.0e-5, 1.0e-5));
}

TEST_CASE("test_matcher_mask_cost_handles_zero_point_sampling_on_cuda", kNativeOpsTags) {
  MMLTK_SKIP_IF_NO_CUDA("CUDA device unavailable; GPU coverage remains unverified");
  auto targets = make_targets();
  targets.packed_masks =
      pack_dense_masks(torch::ones({1, 1, 1}, torch::TensorOptions().dtype(torch::kFloat32)));
  const auto& packed_masks = targets.packed_masks.value();
  targets.packed_masks = rf::PackedTargetMasks{
    packed_masks.bits.to(torch::kCUDA),
    packed_masks.height,
    packed_masks.width,
  };
  auto config = make_mask_loss_config(16);
  auto outputs = make_mask_outputs(1, 1);
  rf::testsupport::move_required_output_tensors(outputs.main, torch::Device(torch::kCUDA));
  outputs.main.pred_masks =
      require_optional_ref(outputs.main.pred_masks, "expected mask outputs for CUDA matcher test")
          .to(torch::kCUDA);
  const auto indices = rf::matcher_indices(outputs, targets, config, true);
  assert_single_trivial_match(indices);
}

TEST_CASE("test_packed_mask_sampling_matches_grid_sample_nearest_boundaries", kNativeOpsTags) {
  MMLTK_SKIP_IF_NO_CUDA("CUDA device unavailable; GPU coverage remains unverified");
  auto dense_masks =
      torch::tensor({{{0.0f, 1.0f, 0.0f, 1.0f}}}, torch::TensorOptions().dtype(torch::kFloat32));
  const auto packed = pack_dense_masks(dense_masks);
  // CLEANUP-IGNORE: Packed-mask boundary coordinates are independent from supervision CUDA fixtures.
  const auto packed_bits = packed.bits.to(torch::kCUDA);
  const auto mask_indices =
      torch::tensor({0}, torch::TensorOptions().dtype(torch::kInt64).device(torch::kCUDA));
  const auto point_coords =
      torch::tensor({{{0.0f, 0.5f},
                      {0.125f, 0.5f},
                      {0.25f, 0.5f},
                      {0.375f, 0.5f},
                      {0.5f, 0.5f},
                      {0.625f, 0.5f},
                      {0.75f, 0.5f},
                      {0.875f, 0.5f},
                      {1.0f, 0.5f}}},
                    torch::TensorOptions().dtype(torch::kFloat32).device(torch::kCUDA));
  const auto sampled = rf::sample_packed_masks_cuda(packed_bits, packed.height, packed.width,
                                                    mask_indices, point_coords);
  const auto dense_cuda = dense_masks.unsqueeze(1).to(torch::kCUDA);
  const auto expected = F::grid_sample(dense_cuda, point_coords.unsqueeze(2).mul(2.0f).sub(1.0f),
                                       F::GridSampleFuncOptions()
                                           .mode(torch::kNearest)
                                           .padding_mode(torch::kBorder)
                                           .align_corners(false))
                            .squeeze(3)
                            .squeeze(1);
  REQUIRE(torch::equal(sampled.cpu(), expected.cpu()));
  const auto two = mask_indices.repeat({2});
  const auto batched = point_coords.repeat({2, 1, 1});
  for (const auto& coords : {point_coords, batched}) {
    CHECK(torch::equal(
        rf::sample_packed_masks_cuda(packed_bits, packed.height, packed.width, two, coords),
        expected.repeat({2, 1})));
    CHECK(torch::equal(
        rf::matcher_point_sample_cuda_forward(dense_cuda.repeat({2, 1, 1, 1}), coords, true)
            .squeeze(1),
        expected.repeat({2, 1})));
  }
  CHECK_THROWS(rf::matcher_point_sample_cuda_forward(dense_cuda, batched, true));
  CHECK_THROWS(rf::sample_packed_masks_cuda(packed_bits, 1, 4, mask_indices, batched));
  const auto inverse = torch::zeros({1, 6}, point_coords.options());
  CHECK_THROWS(rf::sample_packed_masks_cuda(packed_bits, 1, 4, mask_indices, point_coords, inverse,
                                            mask_indices, {}, {}));
  CHECK_THROWS(rf::sample_packed_masks_cuda(packed_bits, 1, 4, mask_indices, point_coords, inverse,
                                            mask_indices, inverse.narrow(1, 0, 5), {}));
  const auto costs = torch::zeros({2}, point_coords.options());
  const auto predictions = torch::zeros({1, 2, 1}, point_coords.options());
  const auto targets = torch::zeros({1, 1}, point_coords.options());
  const auto mask_cost = [&](int64_t padded, int64_t maximum) {
    rf::pairwise_mask_cost_cuda_add_(costs, predictions, targets, mask_indices, mask_indices,
                                     mask_indices, padded, maximum, 1., 1.);
  };
  CHECK_THROWS(mask_cost(1, 1));
  CHECK_THROWS(mask_cost(2, 0));
  CHECK_THROWS(mask_cost(2, std::numeric_limits<int64_t>::max()));
}

TEST_CASE("test_postprocess", kNativeOpsTags) {
  const auto outputs = make_outputs();
  const auto result = rf::postprocess_output_batch_fixed_size(
      rf::RfdetrOutputProjection::batch_view(outputs.main, std::nullopt, true, {}), 100, 100, 2);
  REQUIRE(result.size() == 1);
  REQUIRE(result.counts[0].item<int64_t>() == 2);
  REQUIRE(result.scores.size(1) == 2);
  REQUIRE(result.labels.size(1) == 2);
  REQUIRE(result.boxes.size(1) == 2);
  REQUIRE(result.boxes.size(2) == 4);
  const auto boxes = result.boxes[0].cpu();
  const auto box_values = boxes.accessor<float, 2>();
  REQUIRE(std::fabs(box_values[0][0] - 40.0f) < 1e-4f);
  REQUIRE(std::fabs(box_values[0][1] - 40.0f) < 1e-4f);
  REQUIRE(std::fabs(box_values[0][2] - 60.0f) < 1e-4f);
  REQUIRE(std::fabs(box_values[0][3] - 60.0f) < 1e-4f);
  require_postprocess_batch_views(outputs.main);
  require_postprocess_geometries(select_postprocess_geometries(torch::kCPU));
}

TEST_CASE("test_postprocess_cuda_stream_replacement", "[model][rfdetr][native_ops][cuda]") {
  MMLTK_SKIP_IF_NO_CUDA("CUDA device unavailable; GPU coverage remains unverified");
  // CLEANUP-IGNORE: Each test owns two pooled streams and a guard across different geometry and pending-read lifetimes.
  const auto first_stream = c10::cuda::getStreamFromPool(false, 0);
  const auto second_stream = c10::cuda::getStreamFromPool(false, 0);
  c10::cuda::CUDAStreamGuard first_guard(first_stream);
  const auto first = select_postprocess_geometries(torch::Device(torch::kCUDA, 0));
  GeometrySelections second;
  {
    c10::cuda::CUDAStreamGuard second_guard(second_stream);
    second = select_postprocess_geometries(torch::Device(torch::kCUDA, 0));
  }
  const auto revisited = select_postprocess_geometries(torch::Device(torch::kCUDA, 0));
  require_postprocess_geometries(first);
  require_postprocess_geometries(revisited);
  {
    c10::cuda::CUDAStreamGuard second_guard(second_stream);
    require_postprocess_geometries(second);
  }
}
}  // namespace

TEST_CASE("LSAP solver arrays use the owning node resource and retain capacity",
          "[rfdetr][lsap][numa]") {
  using namespace mmltk::backend::models::rfdetr;
  // CLEANUP-IGNORE: Independent NUMA tests inspect the host topology and use the existing permitted-CPU fixture before different resource admission.
  using namespace mmltk::common::system;
  const auto topology = NumaTopology::Capture();
  const auto selected = sys::test_support::first_permitted_cpu(topology);
  const auto node = selected.node;
  NumaMemoryResource memory(node);
  LsapScratch scratch(&memory);
  scratch.costs = {4, 1, 3, 2, 0, 5};
  scratch.row_indices.resize(2);
  scratch.col_indices.resize(2);
  REQUIRE(solve_rectangular_linear_sum_assignment(
              2, 3, scratch.costs.data(), false, scratch.row_indices.data(),
              scratch.col_indices.data(), scratch.solver) == RectangularLsApStatus::kOk);
  CHECK(scratch.col_indices[0] == 1);
  CHECK(scratch.col_indices[1] == 0);
  auto* duals = scratch.solver.column_duals.data();
  const auto capacity = scratch.solver.column_duals.capacity();
  REQUIRE(solve_rectangular_linear_sum_assignment(
              2, 3, scratch.costs.data(), false, scratch.row_indices.data(),
              scratch.col_indices.data(), scratch.solver) == RectangularLsApStatus::kOk);
  CHECK(scratch.solver.column_duals.data() == duals);
  CHECK(scratch.solver.column_duals.capacity() == capacity);
  CHECK(scratch.costs.get_allocator().resource() == &memory);
  CHECK(scratch.solver.column_duals.get_allocator().resource() == &memory);
  CHECK(scratch.solver.visited_columns.get_allocator().resource() == &memory);
  CHECK(scratch.row_indices.get_allocator().resource() == &memory);
  // Tall and maximizing cases exercise the PMR transpose and sorting workspaces.
  REQUIRE(solve_rectangular_linear_sum_assignment(
              3, 2, scratch.costs.data(), true, scratch.row_indices.data(),
              scratch.col_indices.data(), scratch.solver) == RectangularLsApStatus::kOk);
  CHECK(scratch.solver.transposed_cost.get_allocator().resource() == &memory);
  CHECK(scratch.solver.sorted_indices.get_allocator().resource() == &memory);
}

TEST_CASE("Criterion losses and gradients share one assignment upload under both transports",
          "[rfdetr][matcher][criterion][cuda][numa]") {
  using namespace mmltk::backend::models::rfdetr;
  const bool selected_h2d = GENERATE(true, false);
  const int group = GENERATE(1, 2);
  MMLTK_SKIP_IF_NO_CUDA("CUDA unavailable; criterion transport parity remains unverified");
  c10::cuda::CUDAGuard guard(static_cast<c10::DeviceIndex>(0));
  if (!selected_h2d) {
    int mmap = 0;
    const auto status = cuDeviceGetAttribute(&mmap, static_cast<CUdevice_attribute>(152), 0);
    REQUIRE((status == CUDA_SUCCESS || status == CUDA_ERROR_INVALID_VALUE));
    if (!(status == CUDA_SUCCESS && mmap) && ::access("/dev/gdrdrv", R_OK | W_OK) != 0)
      SKIP("GDR unavailable; criterion GDR loss and gradient parity remain unverified");
  }
  // CLEANUP-IGNORE: Criterion parity owns its device placement after its transport-specific hardware admission.
  const auto execution =
      mmltk::frameworks::gpu::test_support::selected_test_device(0, sys::NumaTopology::Capture());
  const auto& p = execution.placement;
  sys::ScopedExecutionPolicy policy({p.cpus, {}, 0, p.numa_node, -10, false});
  const torch::Device device(torch::kCUDA, 0);
  auto config = make_mask_loss_config();
  config.group_detr = group;
  config.aux_loss = true;
  config.two_stage = true;
  populate_default_detection_weights(config);
  auto targets = make_packed_mask_targets(4, 4, {{1, 1}, {1, 2}, {2, 1}, {2, 2}});
  targets.all_boxes = targets.all_boxes.to(device);
  targets.all_labels = targets.all_labels.to(device);
  targets.packed_masks->bits = targets.packed_masks->bits.to(device);
  targets.target_offsets =
      torch::tensor(targets.offsets, torch::TensorOptions().dtype(torch::kInt64).device(device));
  targets.target_counts =
      torch::tensor(targets.counts, torch::TensorOptions().dtype(torch::kInt64).device(device));

  struct Outcome final {
    CriterionResult losses;
    std::vector<torch::Tensor> gradients;
    MatcherStatistics statistics;
  };

  const auto evaluate = [&](bool h2d) {
    MatcherWorkspace workspace(p.numa_node, h2d);
    workspace.enable_statistics();
    ScopedRuntimeContext scope(nullptr, 0, &workspace);
    auto outputs = make_mask_outputs(4, 4);
    outputs.aux_outputs = {outputs.main, outputs.main};
    outputs.enc_outputs = outputs.main;
    outputs.aux_outputs[0].pred_logits = outputs.main.pred_logits.repeat({1, 2, 1});
    outputs.aux_outputs[0].pred_boxes = outputs.main.pred_boxes.repeat({1, 2, 1});
    outputs.aux_outputs[0].pred_masks = outputs.main.pred_masks->repeat({1, 2, 1, 1});
    std::vector<torch::Tensor> inputs;
    const auto prepare = [&](OutputLayer& layer) {
      layer.pred_logits = layer.pred_logits.to(device).detach().set_requires_grad(true);
      layer.pred_boxes = layer.pred_boxes.to(device).detach().set_requires_grad(true);
      layer.pred_masks = layer.pred_masks->to(device).detach().set_requires_grad(true);
      inputs.push_back(layer.pred_logits);
      inputs.push_back(layer.pred_boxes);
      inputs.push_back(*layer.pred_masks);
    };
    prepare(outputs.main);
    for (auto& layer : outputs.aux_outputs)
      prepare(layer);
    prepare(*outputs.enc_outputs);
    torch::manual_seed(7921);
    auto losses = detection_loss_terms(outputs, targets, config, true, false);
    auto total = weighted_detection_loss(losses, config, device);
    total.backward();
    workspace.complete_assignments(c10::cuda::getCurrentCUDAStream(0).stream());
    REQUIRE(workspace.statistics().completion_dependencies == 1);
    Outcome outcome;
    outcome.losses = std::move(losses);
    outcome.losses.for_each([](CriterionKey, torch::Tensor& loss) { loss = loss.detach().cpu(); });
    for (const auto& input : inputs) {
      REQUIRE(input.grad().defined());
      outcome.gradients.push_back(input.grad().cpu());
    }
    outcome.statistics = workspace.statistics();
    return outcome;
  };
  const auto baseline = evaluate(true);
  const auto observed = evaluate(selected_h2d);
  REQUIRE(observed.losses.size() == baseline.losses.size());
  baseline.losses.for_each([&](CriterionKey key, const torch::Tensor& expected) {
    REQUIRE(torch::allclose(observed.losses.at(key), expected, 1e-6, 1e-6));
  });
  REQUIRE(observed.gradients.size() == baseline.gradients.size());
  for (std::size_t index = 0; index < baseline.gradients.size(); ++index)
    REQUIRE(torch::allclose(observed.gradients[index], baseline.gradients[index], 1e-6, 1e-6));
  REQUIRE(observed.statistics.cost_submissions == 1);
  REQUIRE(observed.statistics.cost_dependencies == 1);
  REQUIRE(observed.statistics.cost_bytes == (2 + 4 + 2 + 2) * sizeof(float));
  REQUIRE(observed.statistics.materializations == 1);
  REQUIRE(observed.statistics.assignment_bytes == 4 * group * 3 * sizeof(std::int64_t));
  REQUIRE(observed.statistics.uploads == 1);
  REQUIRE(observed.statistics.h2d_submissions == (selected_h2d ? 1 : 0));
  REQUIRE(observed.statistics.gdr_writes == (selected_h2d ? 0 : 1));
}

TEST_CASE("native inference requests valid optional mask outputs", kNativeOpsTags) {
  auto config = rf::test_support::small_first_preset_config(rf::ModelTask::Segmentation);
  config.group_detr = 1;
  config.dec_layers = 1;
  config.aux_loss = false;
  rf::NativeRfDetrModel model(config);
  auto& owner = (model);
  owner.eval();
  torch::NoGradGuard no_grad;
  const auto image = torch::zeros({3, 64, 64});
  const auto input = rf::nested_tensor_from_tensor_list({image});
  CHECK_FALSE(owner.forward(input, false).main.pred_masks.has_value());
  const auto output = owner.forward(input, true);
  REQUIRE(output.main.pred_masks.has_value());
  CHECK(output.main.pred_masks->size(1) == config.num_queries);
}

TEST_CASE("Ordinary auxiliary publication controls criterion inventory and mask draws",
          "[model][rfdetr][native_ops][parity][compilation]") {
  rf::testsupport::MatcherExecutionFixture execution;
  rf::ScopedRuntimeContext runtime(nullptr, 0, &execution.workspace);
  const bool segmentation = GENERATE(false, true);
  const int layers = GENERATE(2, 4);
  const bool selective = GENERATE(false, true);
  auto config = rf::native_config_from_preset(rf::model_presets().front());
  config.resolution = 32;
  config.task = (segmentation) ? rf::ModelTask::Segmentation : rf::ModelTask::Detection;
  config.num_classes = 3;
  config.num_queries = config.num_select = 3;
  config.group_detr = 1;
  config.dec_layers = layers;
  rf::NativeRfDetrModel enabled(config);
  config.aux_loss = false;
  rf::NativeRfDetrModel disabled(config);
  std::vector<rf::NormalizedModelStateEntry> state;
  for (const auto& parameter : enabled.named_parameters())
    state.push_back({parameter.key(), parameter.value()});
  for (const auto& buffer : enabled.named_buffers())
    state.push_back({buffer.key(), buffer.value()});
  disabled.commit_normalized_state(disabled.stage_normalized_state(
      state, rf::detail::NormalizedModelStateAdmission::RequiredCore));
  auto targets = make_targets();
  if (segmentation)
    targets.packed_masks = pack_dense_masks(torch::eye(32).unsqueeze(0));
  auto detection = make_config();
  detection.dec_layers = layers;
  detection.aux_loss = false;
  detection.include_masks = segmentation;
  detection.mask_point_sample_ratio = 4;
  rf::populate_default_detection_weights(detection);
  const auto coords = [](int64_t count) {
    return torch::linspace(.01, .99, count * 2).reshape({1, count, 2});
  };
  const rf::LayerMaskSamples fixed{coords(16), coords(48), coords(4)};
  const std::array<rf::LayerMaskSamples, 2> reduced_samples{fixed, fixed};
  const std::vector<rf::LayerMaskSamples> all_samples(static_cast<std::size_t>(layers + 1), fixed);
  const auto input = rf::NestedTensor{
    torch::sin(torch::arange(3 * 32 * 32, torch::kFloat32)).reshape({1, 3, 32, 32}), {}};
  const auto mode = selective ? rf::CompilationMode::kSelective : rf::CompilationMode::kNone;
  torch::NoGradGuard guard;
  for (const bool training : {false, true}) {
    enabled.optimize_for_inference(1, training, mode);
    disabled.optimize_for_inference(1, training, mode);
    auto all = enabled.forward(input, segmentation);
    const auto actual = disabled.forward(input, segmentation);
    REQUIRE(all.aux_outputs.size() == static_cast<std::size_t>(layers - 1));
    REQUIRE(actual.aux_outputs.empty());
    REQUIRE(actual.enc_outputs);
    CHECK(torch::equal(actual.main.pred_logits, all.main.pred_logits));
    CHECK(torch::equal(actual.main.pred_boxes, all.main.pred_boxes));
    CHECK(actual.main.pred_masks.has_value() == (segmentation && !training));
    CHECK(actual.main.sparse_pred_masks.has_value() == (segmentation && training));
    CHECK(actual.enc_outputs->pred_masks.has_value() == (segmentation && !training));
    CHECK(actual.enc_outputs->sparse_pred_masks.has_value() == (segmentation && training));
    const auto num_boxes = torch::tensor(1.F);
    const auto fixed_all =
        rf::detection_loss_terms(all, targets, detection, training, num_boxes, all_samples);
    const auto fixed_actual =
        rf::detection_loss_terms(actual, targets, detection, training, num_boxes, reduced_samples);
    CHECK_FALSE(
        fixed_actual.contains({CriterionTerm::classification, CriterionLayer::auxiliary(0)}));
    CHECK(fixed_actual.contains({CriterionTerm::classification, CriterionLayer::encoder()}));
    CHECK(torch::equal(rf::weighted_detection_loss(fixed_all, detection, torch::kCPU),
                       rf::weighted_detection_loss(fixed_actual, detection, torch::kCPU)));
    auto reduced = all;
    reduced.aux_outputs.clear();
    for (const bool keyed : {false, true}) {
      targets.sampling_keys = keyed ? torch::tensor({73}, torch::kInt64) : torch::Tensor{};
      targets.microbatch_key = 19;
      auto generator = at::detail::getDefaultCPUGenerator();
      const auto rng = generator.get_state();
      const auto expected_losses =
          rf::detection_loss_terms(reduced, targets, detection, training, num_boxes);
      const auto expected_rng = generator.get_state();
      generator.set_state(rng);
      const auto actual_losses =
          rf::detection_loss_terms(actual, targets, detection, training, num_boxes);
      CHECK(torch::equal(expected_rng, generator.get_state()));
      REQUIRE(actual_losses.size() == expected_losses.size());
      expected_losses.for_each([&](rf::CriterionKey key, const torch::Tensor& expected) {
        CHECK(torch::equal(actual_losses.at(key), expected));
      });
      if (keyed || !segmentation)
        CHECK(torch::equal(rng, expected_rng));
      if (keyed) {
        const auto keyed_all =
            rf::detection_loss_terms(all, targets, detection, training, num_boxes);
        CHECK(torch::equal(keyed_all.at({CriterionTerm::classification}),
                           actual_losses.at({CriterionTerm::classification})));
        if (segmentation)
          CHECK(torch::equal(keyed_all.at({CriterionTerm::mask_ce}),
                             actual_losses.at({CriterionTerm::mask_ce})));
      }
    }
  }
}

TEST_CASE("mask materialization follows selected query identity and bounded reusable chunks",
          kNativeOpsTags) {
  rf::OutputTensors output;
  output.pred_logits = torch::tensor({{{-10.F, 8.F}, {10.F, -10.F}, {-10.F, -10.F}}});
  output.pred_boxes = torch::ones({1, 3, 4});
  CHECK_THROWS_AS(rf::select_output_batch_fixed_size(output, 1080, 1920, 500, true),
                  std::runtime_error);
  output.pred_masks = torch::tensor({1.F, -1.F, 1.F}).view({1, 3, 1, 1});
  auto selected = rf::select_output_batch_fixed_size(output, 1080, 1920, 500, true);
  CHECK(selected.scores.size(1) == 6);
  // CLEANUP-IGNORE: Independent ranking tests require explicit expected labels while deliberately expecting different query orders.
  CHECK(selected.labels[0][0].item<int64_t>() == 0);
  CHECK(selected.labels[0][1].item<int64_t>() == 1);
  CHECK(selected.query_indices[0][0].item<int64_t>() == 1);
  CHECK(selected.query_indices[0][1].item<int64_t>() == 0);
  CHECK(selected.mask_logits->numel() == 3);
  rf::SelectedMaskWorkspace workspace;
  auto masks = workspace.Materialize(*selected.mask_logits, selected.query_indices.narrow(1, 0, 2),
                                     1080, 1920);
  CHECK(masks.numel() == 2 * 1080 * 1920);
  CHECK_FALSE(masks[0][0].any().item<bool>());
  CHECK(masks[0][1].all().item<bool>());
  const auto address = masks.data_ptr();
  CHECK(workspace
            .Materialize(*selected.mask_logits, selected.query_indices.narrow(1, 0, 2), 1080, 1920)
            .data_ptr() == address);
  CHECK_THROWS_AS(workspace.Materialize(*selected.mask_logits,
                                        selected.query_indices.narrow(1, 0, 2), 65536, 65536),
                  std::invalid_argument);
  output.pred_masks = torch::ones({1, 2, 1, 1});
  CHECK_THROWS_AS(rf::select_output_batch_fixed_size(output, 2, 2, 2, true), std::invalid_argument);
}

TEST_CASE("Physical ranking precedes slot filtering and keeps stable query mask identity",
          "[model][rfdetr][layout]") {
  for (std::uint32_t background = 0; background < 3; ++background) {
    auto record = rf::native_training_class_layout(catalog::ClassCatalog({"cat", "dog"}));
    record.no_object = rf::NoObjectEncoding::ExplicitBackground;
    std::uint32_t foreground = 0;
    for (std::uint32_t slot = 0; slot < 3; ++slot)
      record.slots[slot] = slot == background
                               ? rf::ModelClassSlot{rf::ClassSlotRole::Background, std::nullopt}
                               : rf::ModelClassSlot{rf::ClassSlotRole::Foreground, foreground++};
    rf::PostprocessLane classes(std::make_shared<const rf::ResolvedClassLayout>(record));
    classes.Prepare(torch::kCPU);
    rf::OutputTensors outputs;
    outputs.pred_logits = torch::full({1, 2, 3}, -8.F);
    outputs.pred_logits.select(2, background).fill_(100.F);
    outputs.pred_logits[0][0][background == 0 ? 1 : 0] = 4.F;
    outputs.pred_logits[0][1][background == 2 ? 1 : 2] = 3.F;
    outputs.pred_boxes =
        torch::tensor({.25F, .25F, .2F, .2F, .75F, .75F, .2F, .2F}).view({1, 2, 4});
    outputs.pred_masks = torch::tensor({8.F, -8.F}).view({1, 2, 1, 1});
    const auto discarded = rf::select_output_batch_fixed_size(outputs, 10, 20, 2, true, &classes);
    CHECK(discarded.counts.item<int64_t>() == 0);
    CHECK(discarded.scores.size(1) == 2);
    CHECK(discarded.query_indices.size(1) == 2);
    const auto selected = rf::select_output_batch_fixed_size(outputs, 10, 20, 4, true, &classes);
    REQUIRE(selected.counts.item<int64_t>() == 2);
    // CLEANUP-IGNORE: Independent ranking tests require explicit expected labels while deliberately expecting different query orders.
    CHECK(selected.labels[0][0].item<int64_t>() == 0);
    CHECK(selected.labels[0][1].item<int64_t>() == 1);
    CHECK(selected.query_indices[0][0].item<int64_t>() == 0);
    CHECK(selected.query_indices[0][1].item<int64_t>() == 1);
    rf::SelectedMaskWorkspace masks;
    const auto materialized =
        masks.Materialize(*selected.mask_logits, selected.query_indices, 10, 20);
    CHECK(materialized[0][0].all().item<bool>());
    CHECK_FALSE(materialized[0][1].any().item<bool>());
  }
  rf::PostprocessLane empty(std::make_shared<const rf::ResolvedClassLayout>(
      rf::native_training_class_layout(catalog::ClassCatalog{})));
  empty.Prepare(torch::kCPU);
  rf::OutputTensors outputs{.pred_logits = torch::full({1, 2, 1}, 100.F),
                            .pred_boxes = torch::zeros({1, 2, 4})};
  const auto empty_selection =
      rf::select_output_batch_fixed_size(outputs, 10, 20, 500, false, &empty);
  CHECK(empty_selection.counts.item<int64_t>() == 0);
  CHECK(empty_selection.labels.numel() == 0);
  CHECK(empty_selection.scores.storage().nbytes() == 0);
  CHECK(empty_selection.labels.storage().nbytes() == 0);
  CHECK(empty_selection.boxes.storage().nbytes() == 0);
  CHECK(empty_selection.boxes.size(1) == 0);
  outputs.pred_masks = torch::ones({1, 2, 1, 1});
  const auto empty_masks = rf::postprocess_output_batch_fixed_size(outputs, 10, 20, 500, &empty);
  REQUIRE(empty_masks.masks);
  CHECK(empty_masks.masks->numel() == 0);
  CHECK(empty_masks.masks->storage().nbytes() == 0);
  outputs.pred_logits = torch::zeros({1, 2, 2});
  CHECK_THROWS(rf::select_output_batch_fixed_size(outputs, 10, 20, 500, false, &empty));
}

TEST_CASE("RF-DETR bounded selection agrees bitwise with the stable post-sigmoid physical order",
          "[model][rfdetr][native_ops][gpu]") {
  namespace rt = mmltk::backend::ml::runtime;
  constexpr std::int64_t q = 513, c = 9, n = q * c;
  const auto head = GENERATE(0, 1, 2);  // boxes, masks, joints
  const auto sparse = GENERATE(false, true);
  const auto scalar = GENERATE(torch::kFloat32, torch::kFloat16, torch::kBFloat16);
  auto layout = rf::unresolved_class_layout(c);
  if (sparse) {
    layout = rf::native_training_class_layout(catalog::ClassCatalog({"first", "second"}));
    layout.slots.resize(c, {rf::ClassSlotRole::Unused, {}});
    std::swap(layout.slots.front(), layout.slots.back());
  }
  auto admitted = std::make_shared<const rf::ResolvedClassLayout>(layout);
  for (const auto device : tensor_fixture::available_devices()) {
    const auto options = torch::TensorOptions().device(device).dtype(torch::kFloat32);
    auto logits = torch::zeros({3, q, c}, options);
    auto flat = logits.flatten(1);
    const std::array leading{std::bit_cast<float>(0x7fc00001U),
                             std::bit_cast<float>(0xffc02468U),
                             INFINITY,
                             -INFINITY,
                             96.F,
                             100.F,
                             65.F,
                             -150.F,
                             0.F};
    flat[0]
        .narrow(0, 0, leading.size())
        .copy_(torch::tensor(at::ArrayRef<float>(leading), options));
    flat[0][n - 1] = std::bit_cast<float>(0x7fc00099U);
    flat[2].fill_(std::bit_cast<float>(0xffc00032U));
    flat[2].slice(0, 1, n, 2).fill_(std::bit_cast<float>(0xffc00091U));
    rf::OutputTensors tensors{
      .pred_logits = logits.to(scalar),
      .pred_boxes = torch::arange(3 * q * 4, options).reshape({3, q, 4}).div_(q)};
    if (head == 1)
      tensors.pred_masks = torch::arange(3 * q * 4, options).reshape({3, q, 2, 2});
    std::array<std::uint16_t, c> joints{};
    if (head == 2) {
      joints.fill(1);
      joints[1] = 0;
      tensors.keypoints_per_class = joints;
      tensors.pred_keypoints = torch::zeros({3, q, c, rf::KeypointPredictionPacket::size}, options);
    }
    rf::PostprocessLane stable(admitted),
        candidate(admitted, rf::PostprocessSelectionMethod::Bounded);
    stable.Prepare(device);
    candidate.Prepare(device);
    const auto probabilities = tensors.pred_logits.to(torch::kFloat32).flatten(1).sigmoid();
    const auto reference = at::argsort(probabilities, true, 1, true);
    rt::AnalysisRankingWork empty;
    const auto no_rows = candidate.Rank(probabilities.narrow(0, 0, 0), 3, &empty);
    CHECK(no_rows.size(0) == 0);
    CHECK(no_rows.size(1) == 3);
    CHECK(empty.operation.empty());
    CHECK(empty.ordered_per_row == 0);
    rf::OutputTensors empty_heads{.pred_logits = tensors.pred_logits.narrow(0, 0, 0),
                                  .pred_boxes = tensors.pred_boxes.narrow(0, 0, 0)};
    const auto empty_batch =
        rf::select_output_batch_fixed_size(empty_heads, 5, 7, 3, false, &candidate, true, &empty);
    CHECK(empty_batch.query_indices.size(0) == 0);
    CHECK(empty_batch.query_indices.size(1) == 3);
    CHECK(empty_batch.counts.numel() == 0);
    CHECK(empty.operation.empty());
    CHECK(empty.ordered_per_row == 0);
    for (const auto k : {std::int64_t{0}, std::int64_t{1}, std::int64_t{19}, n - 1, n, n + 9}) {
      CAPTURE(k, head, sparse, static_cast<int>(scalar));
      rt::AnalysisRankingWork work;
      const auto baseline =
          rf::select_output_batch_fixed_size(tensors, 5, 7, k, head == 1, &stable, true);
      const auto actual =
          rf::select_output_batch_fixed_size(tensors, 5, 7, k, head == 1, &candidate, true, &work);
      CHECK(torch::equal(actual.query_indices, baseline.query_indices));
      CHECK(torch::equal(actual.labels, baseline.labels));
      CHECK(torch::equal(actual.scores.contiguous().view(torch::kInt32),
                         baseline.scores.contiguous().view(torch::kInt32)));
      CHECK(torch::equal(actual.counts, baseline.counts));
      CHECK(torch::equal(actual.boxes, baseline.boxes));
      CHECK(torch::equal(actual.proposals, baseline.proposals));
      if (!sparse && head != 2) {
        const auto ordinals = reference.narrow(1, 0, std::min(k, n));
        CHECK(torch::equal(actual.query_indices * c + actual.labels, ordinals));
        CHECK(torch::equal(actual.scores.contiguous().view(torch::kInt32),
                           probabilities.gather(1, ordinals).contiguous().view(torch::kInt32)));
      }
      if (head == 1) {
        REQUIRE(actual.mask_logits);
        REQUIRE(baseline.mask_logits);
        CHECK(torch::equal(*actual.mask_logits, *baseline.mask_logits));
        if (k)
          CHECK(torch::equal(
              rf::materialize_selected_masks(*actual.mask_logits, actual.query_indices, 5, 7),
              rf::materialize_selected_masks(*baseline.mask_logits, baseline.query_indices, 5, 7)));
      }
      if (head == 2) {
        REQUIRE(actual.keypoints);
        REQUIRE(baseline.keypoints);
        CHECK(torch::equal(actual.keypoints->contiguous().view(torch::kInt32),
                           baseline.keypoints->contiguous().view(torch::kInt32)));
        CHECK(torch::equal(actual.keypoint_counts, baseline.keypoint_counts));
      }
      if (!k)
        CHECK(work.operation.empty());
      else {
        const bool bounded = device.is_cuda() && k <= n / 4;
        CHECK(work.operation == mmltk::frameworks::reflection::enum_name(
                                    bounded ? rf::PostprocessSelectionMethod::Bounded
                                            : rf::PostprocessSelectionMethod::StableSort));
        CHECK(work.ordered_per_row == (bounded ? k : n));
        CHECK(work.key_storage_bytes ==
              (bounded ? probabilities.numel() * sizeof(std::int64_t) : 0));
        CHECK(work.eager_key_bytes ==
              (device.is_cuda() ? probabilities.numel() * sizeof(std::int64_t) : 0));
        CHECK(work.captured_key_bytes == 0);
      }
    }
    const auto small = probabilities.narrow(1, 0, 4).contiguous();
    rt::AnalysisRankingWork retained;
    CHECK(torch::equal(candidate.Rank(small, 1, &retained),
                       at::argsort(small, true, 1, true).narrow(1, 0, 1)));
    CHECK(retained.key_storage_bytes == 0);
    CHECK(retained.captured_key_bytes == 0);
    CHECK(retained.eager_key_bytes ==
          (device.is_cuda() ? probabilities.numel() * sizeof(std::int64_t) : 0));
  }
}

TEST_CASE(
    "Postprocess lanes retain physical ties, permutation, sparse COCO and independent final "
    "results",
    "[model][rfdetr][layout]") {
  auto record = rf::native_training_class_layout(catalog::ClassCatalog({"cat", "dog"}));
  record.slots = {{rf::ClassSlotRole::Foreground, 1U},
                  {rf::ClassSlotRole::Unused, {}},
                  {rf::ClassSlotRole::Foreground, 0U}};
  rf::PostprocessLane lane(std::make_shared<const rf::ResolvedClassLayout>(record));
  lane.Prepare(torch::kCPU);
  const auto logits = torch::zeros({1, 2, 3});
  CHECK(lane.ValidateLogits(logits).data_ptr() == logits.data_ptr());
  CHECK_THROWS(lane.ValidateLogits(torch::zeros({1, 2, 4})));
  rf::OutputTensors outputs{.pred_logits = logits, .pred_boxes = torch::ones({1, 2, 4})};
  const auto first = rf::select_output_batch_fixed_size(outputs, 8, 8, 4, false, &lane);
  REQUIRE(first.counts.item<int64_t>() == 3);
  CHECK(torch::equal(first.labels[0].narrow(0, 0, 3), torch::tensor({1L, 0L, 1L}, torch::kInt64)));
  CHECK(torch::equal(first.query_indices[0].narrow(0, 0, 3),
                     torch::tensor({0L, 0L, 1L}, torch::kInt64)));
  const auto saved = first.labels.clone();
  outputs.pred_logits = torch::randn_like(logits);
  const auto next = rf::select_output_batch_fixed_size(outputs, 8, 8, 4, false, &lane);
  CHECK(torch::equal(first.labels, saved));
  CHECK(first.labels.data_ptr() != next.labels.data_ptr());
  rf::PostprocessLane coco(std::make_shared<const rf::ResolvedClassLayout>(
      rf::coco_class_layout({rf::ClassLayoutOrigin::VerifiedAsset, "fixture", {}})));
  coco.Prepare(torch::kCPU);
  outputs.pred_logits = torch::full({1, 1, 91}, -8.F);
  outputs.pred_logits[0][0][0] = 9.F;
  outputs.pred_logits[0][0][12] = 8.F;
  outputs.pred_logits[0][0][90] = 7.F;
  outputs.pred_boxes = torch::ones({1, 1, 4});
  const auto sparse = rf::select_output_batch_fixed_size(outputs, 10, 20, 3, false, &coco);
  REQUIRE(sparse.counts.item<int64_t>() == 1);
  CHECK(sparse.labels[0][0].item<int64_t>() == 79);
  CHECK(torch::equal(sparse.boxes[0][0], torch::tensor({10.F, 5.F, 20.F, 10.F})));
  outputs.pred_boxes = torch::tensor({-.25F, 1.2F, 1.F, 1.F}).view({1, 1, 4});
  const auto clipped = rf::select_output_batch_fixed_size(outputs, 10, 20, 3, false, &coco);
  CHECK(torch::allclose(clipped.boxes[0][0], torch::tensor({0.F, 7.F, 5.F, 10.F})));
  const auto discarded = rf::select_output_batch_fixed_size(outputs, 10, 20, 2, false, &coco);
  CHECK(discarded.counts.item<int64_t>() == 0);
  CHECK(discarded.scores.size(1) == 2);
  rf::PostprocessLane raw(
      std::make_shared<const rf::ResolvedClassLayout>(rf::unresolved_class_layout(91)));
  raw.Prepare(torch::kCPU);
  const auto unresolved = rf::select_output_batch_fixed_size(outputs, 10, 20, 3, false, &raw);
  CHECK(unresolved.counts.item<int64_t>() == 3);
  CHECK(torch::equal(unresolved.labels[0], torch::tensor({0L, 12L, 90L}, torch::kInt64)));
  const auto none = rf::select_output_batch_fixed_size(outputs, 10, 20, 0, false, &coco);
  CHECK(none.counts.item<int64_t>() == 0);
  CHECK(none.boxes.size(1) == 0);
  auto boxes = torch::tensor({-10.F, -20.F, 50.F, 60.F}).view({1, 4});
  rf::clip_prediction_boxes_(boxes, 2, 4, 18, 9);
  CHECK(torch::equal(boxes, torch::tensor({2.F, 4.F, 18.F, 9.F}).view({1, 4})));
}

TEST_CASE("Postprocess lane device and stream rebind retains earlier final references",
          "[model][rfdetr][layout][gpu]") {
  auto record = rf::native_training_class_layout(catalog::ClassCatalog({"cat"}));
  rf::PostprocessLane lane(std::make_shared<const rf::ResolvedClassLayout>(record));
  const auto first_stream = c10::cuda::getStreamFromPool(false, 0);
  const auto second_stream = c10::cuda::getStreamFromPool(false, 0);
  torch::Tensor first;
  {
    c10::cuda::CUDAStreamGuard guard(first_stream);
    lane.Prepare(torch::Device(torch::kCUDA, 0));
    first = lane.References(
        torch::zeros({1}, torch::TensorOptions().dtype(torch::kInt64).device(torch::kCUDA, 0)));
  }
  {
    c10::cuda::CUDAStreamGuard guard(second_stream);
    const auto indices =
        torch::zeros({1}, torch::TensorOptions().dtype(torch::kInt64).device(torch::kCUDA, 0));
    CHECK_THROWS(lane.References(indices));
    lane.Prepare(indices.device());
    CHECK(lane.References(indices).cpu().item<int64_t>() == 0);
  }
  {
    c10::cuda::CUDAStreamGuard guard(first_stream);
    CHECK(first.cpu().item<int64_t>() == 0);
  }
}

TEST_CASE(
    "Postprocess CPU scale retains storage and preserves valid geometry on construction failure",
    kNativeOpsTags) {
  rf::PostprocessLane lane(
      std::make_shared<const rf::ResolvedClassLayout>(rf::unresolved_class_layout(2)));
  lane.Prepare(torch::kCPU);
  rf::OutputTensors outputs{.pred_logits = torch::zeros({1, 1, 2}),
                            .pred_boxes = torch::ones({1, 1, 4}, torch::kFloat16)};
  const auto first = rf::select_output_batch_fixed_size(outputs, 10, 20, 2, false, &lane);
  // Keep the actual allocation alive: a replacement cannot recycle its address.
  const auto original_scale = lane.RetainedBoxScale();
  REQUIRE(original_scale.defined());
  CHECK(original_scale.scalar_type() == torch::kFloat32);
  CHECK(torch::equal(original_scale, torch::tensor({20.F, 10.F, 20.F, 10.F}).view({1, 1, 4})));
  const auto repeated = rf::select_output_batch_fixed_size(outputs, 10, 20, 2, false, &lane);
  CHECK(lane.RetainedBoxScale().data_ptr() == original_scale.data_ptr());
  CHECK(torch::equal(first.boxes, repeated.boxes));
  CHECK(torch::equal(first.boxes, rf::select_output_batch_fixed_size(outputs, 10, 20, 2).boxes));
  const auto changed = rf::select_output_batch_fixed_size(outputs, 30, 40, 2, false, &lane);
  const auto changed_scale = lane.RetainedBoxScale();
  CHECK(changed_scale.data_ptr() != original_scale.data_ptr());
  CHECK(torch::equal(changed.boxes[0][0], torch::tensor({20.F, 15.F, 40.F, 30.F})));
  CHECK(torch::equal(first.boxes[0][0], torch::tensor({10.F, 5.F, 20.F, 10.F})));
  // Dense scale construction cannot use sparse tensor options. Its failure must
  // leave both the old tensor and its matching geometry available for reuse.
  const auto sparse = outputs.pred_boxes.to(torch::kFloat32).to_sparse();
  CHECK_THROWS(lane.BoxScale(sparse, 50, 60));
  CHECK(lane.RetainedBoxScale().data_ptr() == changed_scale.data_ptr());
  CHECK(lane.BoxScale(outputs.pred_boxes, 30, 40).data_ptr() == changed_scale.data_ptr());
  CHECK(torch::equal(changed_scale, torch::tensor({40.F, 30.F, 40.F, 30.F}).view({1, 1, 4})));
}

TEST_CASE("Postprocess lanes retain scale allocations across round-robin CUDA selections",
          "[model][rfdetr][native_ops][gpu]") {
  MMLTK_SKIP_IF_NO_CUDA("CUDA device unavailable; lane storage coverage remains unverified");
  const auto layout =
      std::make_shared<const rf::ResolvedClassLayout>(rf::unresolved_class_layout(2));
  constexpr std::size_t lane_count = 3;
  std::array<rf::PostprocessLane, lane_count> lanes{
    rf::PostprocessLane(layout), rf::PostprocessLane(layout), rf::PostprocessLane(layout)};
  const std::array streams{c10::cuda::getStreamFromPool(false, 0),
                           c10::cuda::getStreamFromPool(false, 0),
                           c10::cuda::getStreamFromPool(false, 0)};
  std::array<rf::OutputTensors, lane_count> outputs;
  std::array<torch::Tensor, lane_count> retained_scales;
  std::array<std::array<rf::PostprocessedSelection, lane_count>, 4> selections;
  for (std::size_t index = 0; index < lanes.size(); ++index) {
    c10::cuda::CUDAStreamGuard guard(streams[index]);
    lanes[index].Prepare(torch::Device(torch::kCUDA, 0));
    const auto options = torch::TensorOptions().device(torch::kCUDA, 0).dtype(torch::kFloat16);
    outputs[index] = {.pred_logits = torch::zeros({1, 1, 2}, options),
                      .pred_boxes = torch::ones({1, 1, 4}, options)};
  }
  for (std::size_t round = 0; round < selections.size(); ++round) {
    for (std::size_t index = 0; index < lanes.size(); ++index) {
      c10::cuda::CUDAStreamGuard guard(streams[index]);
      selections[round][index] =
          rf::select_output_batch_fixed_size(outputs[index], 80, 160, 2, false, &lanes[index]);
      const auto scale = lanes[index].RetainedBoxScale();
      REQUIRE(scale.defined());
      CHECK(scale.scalar_type() == torch::kFloat32);
      if (round == 0)
        retained_scales[index] = scale;
      CHECK(scale.data_ptr() == retained_scales[index].data_ptr());
    }
  }
  for (std::size_t index = 0; index < lanes.size(); ++index) {
    c10::cuda::CUDAStreamGuard guard(streams[index]);
    CHECK(retained_scales[index].data_ptr() !=
          retained_scales[(index + 1) % lanes.size()].data_ptr());
    CHECK(torch::equal(retained_scales[index].cpu(),
                       torch::tensor({160.F, 80.F, 160.F, 80.F}).view({1, 1, 4})));
    for (const auto& round : selections) {
      CHECK(
          torch::equal(round[index].boxes.cpu(),
                       torch::tensor({80.F, 40.F, 160.F, 80.F}).view({1, 1, 4}).expand({1, 2, 4})));
      CHECK(torch::equal(round[index].labels.cpu(), torch::tensor({{0L, 1L}}, torch::kInt64)));
    }
  }
}

TEST_CASE(
    "Postprocess scale replacement retains pending reads through geometry stream and device "
    "changes",
    "[model][rfdetr][native_ops][gpu][custody]") {
  MMLTK_SKIP_IF_NO_CUDA(
      "CUDA device unavailable; pending scale custody coverage remains unverified");
  rf::PostprocessLane lane(
      std::make_shared<const rf::ResolvedClassLayout>(rf::unresolved_class_layout(2)));
  // CLEANUP-IGNORE: Each test owns two pooled streams and a guard across different geometry and pending-read lifetimes.
  const auto first_stream = c10::cuda::getStreamFromPool(false, 0);
  const auto second_stream = c10::cuda::getStreamFromPool(false, 0);
  c10::cuda::CUDAStreamGuard first_guard(first_stream);
  const auto boxes = torch::empty({1, 1, 4}, torch::TensorOptions().device(torch::kCUDA, 0));
  const auto original_scale = lane.BoxScale(boxes, 10, 20);
  const auto pending_copy = torch::empty_like(original_scale);
  // Warm the second stream's allocator before holding an unfinished first read.
  {
    c10::cuda::CUDAStreamGuard second_guard(second_stream);
    const auto warm = torch::empty_like(original_scale);
  }
  first_stream.synchronize();
  second_stream.synchronize();
  test::TestGate gate("pending postprocess scale read");
  REQUIRE(test::launch_test_gate(first_stream.stream(), gate) == cudaSuccess);
  const test::ScopedTestCleanup settle([&] {
    gate.Release();
    static_cast<void>(cudaStreamSynchronize(first_stream.stream()));
    static_cast<void>(cudaStreamSynchronize(second_stream.stream()));
  });
  REQUIRE(gate.WaitEntered(std::chrono::seconds{5}));
  MMLTK_REQUIRE_CUDA(cudaMemcpyAsync(pending_copy.data_ptr(), original_scale.data_ptr(),
                                     4 * sizeof(float), cudaMemcpyDeviceToDevice,
                                     first_stream.stream()));
  {
    c10::cuda::CUDAStreamGuard second_guard(second_stream);
    const auto rebound = lane.BoxScale(boxes, 10, 20);
    CHECK(rebound.data_ptr() != original_scale.data_ptr());
    CHECK(lane.BoxScale(boxes, 10, 20).data_ptr() == rebound.data_ptr());
    const auto changed = lane.BoxScale(boxes, 30, 40);
    CHECK(changed.data_ptr() != rebound.data_ptr());
    CHECK(torch::equal(rebound.cpu(), torch::tensor({20.F, 10.F, 20.F, 10.F}).view({1, 1, 4})));
    CHECK(torch::equal(changed.cpu(), torch::tensor({40.F, 30.F, 40.F, 30.F}).view({1, 1, 4})));
    const auto cpu_scale = lane.BoxScale(torch::empty({0}), 30, 40);
    CHECK(cpu_scale.device().is_cpu());
    CHECK(torch::equal(cpu_scale, changed.cpu()));
  }
  // Every replacement completed while the original allocation still has a queued read.
  CHECK(cudaStreamQuery(first_stream.stream()) == cudaErrorNotReady);
  gate.Release();
  CHECK(torch::equal(pending_copy.cpu(), torch::tensor({20.F, 10.F, 20.F, 10.F}).view({1, 1, 4})));
  CHECK(torch::equal(original_scale.cpu(), pending_copy.cpu()));
}

TEST_CASE("matcher focal alpha changes dense and CUDA assignments consistently",
          "[model][rfdetr][matcher]") {
  const auto device = GENERATE(torch::kCPU, torch::kCUDA);
  if (device == torch::kCUDA && test::checked_cuda_device_count() == 0)
    SKIP("CUDA device unavailable");
  auto outputs = make_outputs();
  outputs.main.pred_logits = torch::tensor({{{0.F, 0.F, 0.F}, {0.F, 2.F, 0.F}}}).to(device);
  outputs.main.pred_boxes =
      torch::tensor({{{.5F, .5F, .2F, .2F}, {.7F, .5F, .2F, .2F}}}).to(device);
  auto config = make_config();
  config.set_cost_class = 1;
  config.set_cost_bbox = 5;
  config.set_cost_giou = 0;
  const auto targets = make_targets();
  for (const double alpha : {.25, .8}) {
    config.focal_alpha = alpha;
    const auto indices = rf::matcher_indices(outputs, targets, config, true);
    assert_single_image_match_count(indices, 1);
    CHECK(indices[0].first.item<std::int64_t>() == (alpha == .25 ? 1 : 0));
  }
}

TEST_CASE("CUDA matcher keeps exact grouped assignments for repeated and reordered target ranges",
          "[model][rfdetr][matcher][cuda][numa]") {
  MMLTK_SKIP_IF_NO_CUDA("CUDA unavailable; compact assignment coverage remains unverified");
  const int groups = GENERATE(1, 2);
  c10::cuda::CUDAGuard guard(static_cast<c10::DeviceIndex>(0));
  const auto execution =
      mmltk::frameworks::gpu::test_support::selected_test_device(0, sys::NumaTopology::Capture());
  const auto& p = execution.placement;
  sys::ScopedExecutionPolicy policy({p.cpus, {}, 0, p.numa_node, -10, false});
  const torch::Device device(torch::kCUDA, 0);
  auto targets = make_image_targets(torch::full({6, 4}, .2F), torch::zeros({6}, torch::kInt64),
                                    torch::ones({6}), 4);
  targets.counts = {0, 4, 2, 4};
  targets.offsets = {0, 2, 0, 2};
  targets.all_labels = targets.all_labels.to(device);
  targets.all_boxes = targets.all_boxes.to(device);
  CHECK(targets.image(1).boxes.data_ptr() == targets.image(3).boxes.data_ptr());
  CHECK(targets.image(2).labels.data_ptr() == targets.all_labels.data_ptr());
  auto config = make_config();
  config.group_detr = groups;
  rf::MatcherWorkspace workspace(p.numa_node, true);
  workspace.enable_statistics();
  rf::ScopedRuntimeContext runtime(nullptr, 0, &workspace);
  for (const int queries : {2, 6}) {
    rf::ModelOutputs outputs;
    outputs.main.pred_logits =
        torch::zeros({4, queries, config.num_classes}, torch::TensorOptions().device(device));
    outputs.main.pred_boxes =
        torch::full({4, queries, 4}, .2F, torch::TensorOptions().device(device));
    const auto before = workspace.statistics();
    const auto matches = rf::matcher_indices(outputs, targets, config, true);
    REQUIRE(matches.size() == 4);
    for (size_t image = 0; image < targets.counts.size(); ++image) {
      const auto count = std::min<int64_t>(queries / groups, targets.counts[image]);
      const auto diagonal = torch::arange(count, torch::kInt64);
      REQUIRE(matches[image].first.numel() == groups * count);
      for (int group = 0; group < groups; ++group) {
        REQUIRE(torch::equal(matches[image].first.narrow(0, group * count, count),
                             diagonal + group * (queries / groups)));
        REQUIRE(torch::equal(matches[image].second.narrow(0, group * count, count), diagonal));
      }
    }
    REQUIRE(workspace.statistics().cost_bytes - before.cost_bytes == sizeof(float) * queries * 10);
    REQUIRE(workspace.statistics().cost_submissions - before.cost_submissions == 1);
    REQUIRE(workspace.statistics().cost_dependencies - before.cost_dependencies == 1);
    auto invalid = targets;
    invalid.batch_size = 3;
    REQUIRE_THROWS_AS(rf::matcher_indices(outputs, invalid, config, true), std::runtime_error);
    REQUIRE_THROWS_AS(invalid.image(3), std::out_of_range);
    invalid = targets;
    invalid.offsets[1] = 4;
    REQUIRE_THROWS_AS(invalid.image(1), std::invalid_argument);
    REQUIRE_THROWS(rf::matcher_indices(outputs, invalid, config, true));
    invalid = targets;
    invalid.counts[1] = -1;
    REQUIRE_THROWS(rf::matcher_indices(outputs, invalid, config, true));
    invalid = targets;
    invalid.counts.pop_back();
    REQUIRE_THROWS_AS(invalid.image(1), std::invalid_argument);
    REQUIRE_THROWS(rf::matcher_indices(outputs, invalid, config, true));
  }
  rf::ModelOutputs no_targets;
  no_targets.main.pred_logits =
      torch::zeros({4, 2, config.num_classes}, torch::TensorOptions().device(device));
  no_targets.main.pred_boxes = torch::zeros({4, 2, 4}, torch::TensorOptions().device(device));
  targets.counts = {0, 0, 0, 0};
  targets.offsets = {0, 0, 0, 0};
  targets.all_labels = torch::Tensor{};
  const auto no_target_matches = rf::matcher_indices(no_targets, targets, config, true);
  REQUIRE(no_target_matches.size() == 4);
  for (const auto& match : no_target_matches)
    REQUIRE(match.first.numel() == 0);
  rf::ModelOutputs empty;
  empty.main.pred_logits =
      torch::empty({0, 2, config.num_classes}, torch::TensorOptions().device(device));
  empty.main.pred_boxes = torch::empty({0, 2, 4}, torch::TensorOptions().device(device));
  targets.batch_size = 0;
  targets.counts.clear();
  targets.offsets.clear();
  const auto before = workspace.statistics();
  REQUIRE(rf::matcher_indices(empty, targets, config, true).empty());
  REQUIRE(workspace.statistics().cost_submissions == before.cost_submissions);
}

TEST_CASE("GroupPose packet selects the fixed upstream channels by native field identity",
          "[rfdetr][keypoints]") {
  STATIC_REQUIRE(Packet::size == 8);
  STATIC_REQUIRE(sizeof(rf::KeypointPrediction) / sizeof(float) == Packet::size);
  STATIC_REQUIRE(offsetof(rf::KeypointPrediction, x) / sizeof(float) ==
                 Packet::index<^^rf::KeypointPrediction::x>());
  STATIC_REQUIRE(offsetof(rf::KeypointPrediction, findable_logit) / sizeof(float) ==
                 Packet::index<^^rf::KeypointPrediction::findable_logit>());
  STATIC_REQUIRE(offsetof(rf::KeypointPrediction, class_logit) / sizeof(float) ==
                 Packet::index<^^rf::KeypointPrediction::class_logit>());
  const auto tensor = torch::arange(8, torch::kFloat32).reshape({1, 1, 1, 8});
  CHECK(Packet::select<^^rf::KeypointPrediction::x>(tensor, -1).item<float>() == 0.F);
  CHECK(Packet::select<^^rf::KeypointPrediction::y>(tensor, -1).item<float>() == 1.F);
  CHECK(Packet::select<^^rf::KeypointPrediction::findable_logit>(tensor, -1).item<float>() == 2.F);
  CHECK(Packet::select<^^rf::KeypointPrediction::visible_logit>(tensor, -1).item<float>() == 3.F);
  CHECK(Packet::select<^^rf::KeypointPrediction::log_l11>(tensor, -1).item<float>() == 4.F);
  CHECK(Packet::select<^^rf::KeypointPrediction::l21>(tensor, -1).item<float>() == 5.F);
  CHECK(Packet::select<^^rf::KeypointPrediction::log_l22>(tensor, -1).item<float>() == 6.F);
  CHECK(Packet::select<^^rf::KeypointPrediction::class_logit>(tensor, -1).item<float>() == 7.F);
}

TEST_CASE("GroupPose tensor layouts retain empty slots and reject malformed extents",
          "[rfdetr][keypoints]") {
  const rf::KeypointTensorLayout empty;
  CHECK(empty.compact_count() == 0);
  CHECK(empty.padded_count() == 0);
  CHECK(empty.active_mask().sizes() == c10::IntArrayRef({0, 0}));
  CHECK_FALSE(empty.class_mask()[0][0].item<bool>());
  CHECK(rf::KeypointTensorLayout::from_active_mask(empty.active_mask()).counts().empty());
  CHECK_THROWS(empty.pad(torch::zeros({1, 1, 0, 8})));
  const rf::KeypointTensorLayout inactive(std::array<std::uint16_t, 2>{0, 0});
  CHECK(inactive.active_mask().sizes() == c10::IntArrayRef({2, 0}));
  CHECK(rf::KeypointTensorLayout::from_active_mask(inactive.active_mask()).slot_count() == 2);
  const auto zero = inactive.pad(torch::zeros({1, 1, 0, 8}));
  CHECK(zero.sizes() == c10::IntArrayRef({1, 1, 0, 8}));
  CHECK(torch::equal(inactive.class_logits(zero, inactive.active_mask(), 3),
                     torch::zeros({1, 1, 3})));
  const rf::KeypointTensorLayout mixed(std::array<std::uint16_t, 3>{2, 0, 1});
  CHECK(mixed.compact_count() == 3);
  CHECK(mixed.maximum_joints() == 2);
  CHECK(mixed.padded_count() == 6);
  CHECK(mixed.compact_offset(1) == 2);
  CHECK(mixed.compact_offset(2) == 2);
  CHECK(mixed.compact_offset(3) == 3);
  CHECK(mixed.padded_offset(2) == 4);
  CHECK(mixed.padded_offset(3) == 6);
  CHECK_THROWS(mixed.compact_offset(4));
  CHECK_THROWS(mixed.padded_offset(4));
  CHECK_THROWS(mixed.pad(torch::zeros({1, 1, 2, 8})));
  CHECK_THROWS(mixed.pad(torch::zeros({1, 1, 3, 7})));
  CHECK_THROWS(mixed.pad(torch::zeros({1, 3, 8})));
  const auto padded = mixed.pad(torch::zeros({1, 1, 3, 8}));
  CHECK_THROWS(mixed.class_logits(padded, mixed.active_mask(), 2));
  CHECK_THROWS(mixed.class_logits(padded, inactive.active_mask(), 3));
  CHECK_THROWS(mixed.class_logits(torch::zeros({1, 1, 5, 8}), mixed.active_mask(), 3));
  for (const auto& mask :
       {torch::Tensor{}, torch::zeros({2, 2}), torch::zeros({1, 2, 2}, torch::kBool),
        torch::tensor({{false, true}}, torch::kBool), torch::zeros({2, 3}, torch::kBool),
        torch::zeros({0, 1}, torch::kBool), torch::zeros({4097, 0}, torch::kBool),
        torch::ones({1, 257}, torch::kBool), torch::ones({257, 1}, torch::kBool)})
    CHECK_THROWS(rf::KeypointTensorLayout::from_active_mask(mask));
}

TEST_CASE(
    "GroupPose compact joints preserve precision, visibility, class masks and finite gradients",
    "[rfdetr][keypoints]") {
  const std::array<std::uint16_t, 3> counts{2, 0, 1};
  const rf::KeypointTensorLayout layout(counts);
  const auto active = layout.active_mask(), mask = layout.class_mask();
  CHECK(std::ranges::equal(rf::KeypointTensorLayout::from_active_mask(active).counts(), counts));
  REQUIRE(mask.sizes() == c10::IntArrayRef({4, 4}));
  CHECK_FALSE(mask[0].any().item<bool>());
  CHECK_FALSE(mask.select(1, 0).any().item<bool>());
  CHECK_FALSE(mask[1][2].item<bool>());
  CHECK(mask[1][3].item<bool>());
  CHECK_THROWS(
      rf::KeypointTensorLayout::from_active_mask(torch::tensor({{false, true}}, torch::kBool)));
  CHECK_THROWS(rf::KeypointTensorLayout::from_active_mask(torch::zeros({2, 3}, torch::kBool)));
  for (const auto dtype : {torch::kFloat32, torch::kFloat16, torch::kBFloat16}) {
    CAPTURE(dtype);
    const auto options = torch::TensorOptions().dtype(dtype);
    auto delta = torch::ones({1, 2, 3, 8}, options);
    delta[0][0][0][0] = std::numeric_limits<float>::infinity();
    delta[0][0][1][4] = std::numeric_limits<float>::quiet_NaN();
    delta.set_requires_grad(true);
    auto boxes = torch::tensor({{{.5F, .25F, .2F, .4F}, {.5F, .25F, .2F, .4F}}}, options)
                     .set_requires_grad(true);
    const auto compact = rf::refine_keypoints(delta, boxes);
    const auto padded = layout.pad(compact);
    REQUIRE(padded.sizes() == c10::IntArrayRef({1, 2, 6, 8}));
    CHECK(torch::isfinite(padded).all().item<bool>());
    CHECK(padded[0][0][0][0].item<float>() == .5F);
    CHECK(padded[0][0][1][4].item<float>() == 0.F);
    CHECK(torch::equal(padded.narrow(2, 2, 2), torch::zeros_like(padded.narrow(2, 2, 2))));
    CHECK(torch::equal(padded.narrow(2, 5, 1), torch::zeros_like(padded.narrow(2, 5, 1))));
    // Channels 2/3 are logits and 4/5/6 raw Cholesky entries, never squashed.
    CHECK(padded[0][1][4][6].item<float>() == 1.F);
    const auto logits = layout.class_logits(padded, active, 4);
    CHECK(torch::equal(logits,
                       torch::tensor({{{2.F, 0.F, 1.F, 0.F}, {2.F, 0.F, 1.F, 0.F}}}, options)));
    (padded.to(torch::kFloat32).sum() + logits.to(torch::kFloat32).sum()).backward();
    CHECK(torch::isfinite(boxes.grad()).all().item<bool>());
    CHECK(torch::isfinite(delta.grad()).all().item<bool>());
    CHECK(delta.grad()[0][0][0][0].item<float>() == 0.F);
  }
}

TEST_CASE("Conditional joint queries match linear primitive outputs and VJPs across precisions",
          "[rfdetr][keypoints][cuda]") {
  MMLTK_SKIP_IF_NO_CUDA("CUDA unavailable; conditional query AMP coverage remains unverified");
  c10::cuda::CUDAGuard device_guard(0);
  tensor_fixture::FullMatrixPrecision precision;
  const auto options = torch::TensorOptions().device(torch::kCUDA, 0).dtype(torch::kFloat32);
  for (const auto& [device, dtype] : tensor_fixture::available_amp_precisions()) {
    if (!device.is_cuda())
      continue;
    CAPTURE(dtype);
    rf::detail::ConditionalQueryInitializer initializer(16, 4, 8);
    initializer.to(device);
    {
      torch::NoGradGuard guard;
      for (const auto& parameter : initializer.named_parameters())
        parameter.value().copy_(torch::linspace(-.3, .4, parameter.value().numel(), options)
                                    .reshape_as(parameter.value()));
    }
    auto reference = tensor_fixture::independent_parameters(initializer);
    auto condition =
        torch::linspace(-.8, .9, 2 * 3 * 16, options).reshape({2, 3, 16}).set_requires_grad(true);
    auto reference_condition = tensor_fixture::independent_leaf(condition);
    torch::Tensor actual, expected;
    {
      mmltk::backend::ml::cuda::TorchAutocastScope autocast(dtype != torch::kFloat32, dtype);
      actual = initializer.forward(condition);
      // The pinned Python initializer uses aten::linear at every rank-four
      // boundary; independent leaves retain its fused bias and AMP VJPs.
      const auto hidden = at::gelu(at::linear(reference_condition.unsqueeze(-2),
                                              reference.at("adaLN_modulation.0.weight"),
                                              reference.at("adaLN_modulation.0.bias")));
      const auto modulation = at::linear(hidden, reference.at("adaLN_modulation.2.weight"),
                                         reference.at("adaLN_modulation.2.bias"))
                                  .chunk(3, -1);
      const auto queries = at::layer_norm(reference.at("queries"), {8}, {}, {}, 1e-5);
      expected = at::linear((modulation[0] + 1.0) * queries + modulation[1],
                            reference.at("out_proj.weight"), reference.at("out_proj.bias")) *
                     modulation[2] +
                 reference.at("queries");
    }
    CHECK(torch::equal(actual, expected));
    const auto cotangent = torch::linspace(-.4, .6, actual.numel(), options).reshape_as(actual);
    (actual * cotangent).sum().backward();
    (expected * cotangent).sum().backward();
    CHECK(torch::equal(condition.grad(), reference_condition.grad()));
    for (const auto& parameter : initializer.named_parameters()) {
      CAPTURE(parameter.key());
      REQUIRE(parameter.value().grad().defined());
      CHECK(torch::isfinite(parameter.value().grad()).all().item<bool>());
      CHECK(torch::equal(parameter.value().grad(), reference.at(parameter.key()).grad()));
    }
  }
}

TEST_CASE("PE-Core positions and RoPE admit dynamic geometry without learned-state mutation",
          "[rfdetr][backbone][pe_core][gpu]") {
  REQUIRE(test::checked_cuda_device_count() > 0);
  for (const auto filename : {"rf-detr-atto.pth", "rf-detr-femto.pth", "rf-detr-pico.pth"}) {
    auto config =
        rf::native_config_from_preset(*rf::find_model_preset_by_weight_filename(filename));
    config.group_detr = 1;
    config.num_queries = config.num_select = 3;
    rf::NativeRfDetrModel model(config);
    model.eval();
    const auto parameters = model.named_parameters();
    const auto position = parameters["backbone.0.encoder.model.pos_embed"].clone();
    const auto buffers_before = model.named_buffers().size();
    torch::NoGradGuard guard;
    for (const auto extent : {2, 3, 2}) {
      const auto side = config.patch_size * config.num_windows * extent;
      const auto output = model.forward({torch::rand({1, 3, side, side}), {}}, false);
      CHECK(output.main.pred_logits.sizes() == c10::IntArrayRef({1, 3, config.num_classes}));
      CHECK(torch::isfinite(output.main.pred_boxes).all().item<bool>());
      CHECK(torch::equal(parameters["backbone.0.encoder.model.pos_embed"], position));
      CHECK(model.named_buffers().size() == buffers_before);
    }
    model.to(torch::Device(torch::kCUDA, 0));
    const auto side = config.patch_size * config.positional_encoding_size;
    const auto input = torch::rand({1, 3, side, side},
                                   torch::TensorOptions().device(torch::Device(torch::kCUDA, 0)));
    const auto expected = model.forward({input, {}}, false);
    for (const bool sealed : {false, true}) {
      if (sealed)
        model.freeze_inference_weights();
      auto clone = model.make_inference_clone(1, rf::CompilationMode::kNone);
      const auto copied = clone->named_parameters();
      for (const auto& entry : model.named_parameters())
        CHECK((copied[entry.key()].data_ptr() == entry.value().data_ptr()) == sealed);
      const auto actual = clone->forward({input, {}}, false);
      CHECK(torch::allclose(actual.main.pred_logits, expected.main.pred_logits, 2e-4, 2e-4));
      CHECK(torch::allclose(actual.main.pred_boxes, expected.main.pred_boxes, 2e-4, 2e-4));
      CHECK(clone->named_buffers().size() == buffers_before);
    }
    CHECK(torch::equal(model.named_parameters()["backbone.0.encoder.model.pos_embed"].cpu(),
                       position));
  }
}

TEST_CASE(
    "Keypoint objectives keep visibility masks finite derivatives and class-local normalizers",
    "[rfdetr][criterion][keypoints]") {
  const rf::KeypointTensorLayout layout(std::vector<std::uint16_t>{2, 0, 1});
  for (const auto& device : tensor_fixture::available_devices()) {
    const auto options = torch::TensorOptions().device(device);
    auto predictions =
        torch::zeros({4, layout.padded_count(), Packet::size}, options).set_requires_grad(true);
    const auto targets = torch::tensor({{{.5F, 0.F, 2.F}, {.25F, 0.F, 1.F}},
                                        {{0.F, 0.F, 0.F}, {0.F, 0.F, 0.F}},
                                        {{0.F, 0.F, 0.F}, {0.F, 0.F, 0.F}},
                                        {{0.F, 0.F, 0.F}, {0.F, 0.F, 0.F}}},
                                       options);
    const auto classes = torch::tensor({0, 1, 2, 3}, options.dtype(torch::kInt64));
    const auto areas = torch::full({4}, .25, options);
    const auto losses = rf::keypoint_losses(predictions, targets, classes, areas, layout);
    CHECK(losses.l1[0].item<float>() == Catch::Approx(.75));
    CHECK(losses.nll[0].item<float>() == Catch::Approx(.3125));
    for (const auto& loss : {losses.findable, losses.visible}) {
      CHECK(loss[0].item<float>() == Catch::Approx(std::log(2.)));
      CHECK(loss[2].item<float>() == Catch::Approx(std::log(2.)));
      CHECK(loss[1].item<float>() == 0.F);
      CHECK(loss[3].item<float>() == 0.F);
    }
    (losses.l1 + losses.findable + losses.visible + losses.nll).sum().backward();
    REQUIRE(torch::isfinite(predictions.grad()).all().item<bool>());
    CHECK(Packet::select<^^rf::KeypointPrediction::x>(predictions.grad(), -1)
              .index({0, 0})
              .item<float>() == Catch::Approx(-2.));
    CHECK(Packet::select<^^rf::KeypointPrediction::findable_logit>(predictions.grad(), -1)
              .index({0, 0})
              .item<float>() == Catch::Approx(-.25));
    CHECK(Packet::select<^^rf::KeypointPrediction::visible_logit>(predictions.grad(), -1)
              .index({0, 1})
              .item<float>() == Catch::Approx(.25));
    for (int fault = 0; fault < 4; ++fault) {
      auto invalid = predictions.detach().clone();
      const auto channel = fault == 0   ? Packet::index<^^rf::KeypointPrediction::x>()
                           : fault == 1 ? Packet::index<^^rf::KeypointPrediction::findable_logit>()
                                        : Packet::index<^^rf::KeypointPrediction::log_l11>();
      invalid.index_put_({0, 0, static_cast<int64_t>(channel)},
                         fault == 3 ? 100.F : std::numeric_limits<float>::infinity());
      invalid.set_requires_grad(true);
      const auto value = rf::keypoint_losses(invalid, targets, classes, areas, layout);
      auto total = (value.l1 + value.findable + value.visible + value.nll).sum();
      REQUIRE(torch::isfinite(total).item<bool>());
      total.backward();
      REQUIRE(torch::isfinite(invalid.grad()).all().item<bool>());
      if (fault == 1)
        CHECK(value.findable[0].item<float>() == Catch::Approx(std::log(2.)));
      if (fault >= 2)
        CHECK(value.nll[0].item<float>() == Catch::Approx(.125));
    }
    auto concentrated = predictions.detach().clone();
    Packet::select<^^rf::KeypointPrediction::log_l11>(concentrated, -1).fill_(1);
    Packet::select<^^rf::KeypointPrediction::log_l22>(concentrated, -1).fill_(1);
    auto coincident = targets.clone();
    coincident.narrow(-1, 0, 2).zero_();
    CHECK(rf::keypoint_losses(concentrated, coincident, classes, areas, layout)
              .nll[0]
              .item<float>() == Catch::Approx(-2.));
    const auto empty = rf::keypoint_losses(predictions.narrow(0, 0, 0), targets.narrow(0, 0, 0),
                                           classes.narrow(0, 0, 0), areas.narrow(0, 0, 0), layout);
    CHECK(empty.l1.numel() == 0);
    REQUIRE_THROWS(
        rf::keypoint_losses(predictions.narrow(1, 0, 1), targets, classes, areas, layout));
  }
}

TEST_CASE(
    "Keypoint criterion includes every grouped auxiliary and encoder loss in the shared objective",
    "[rfdetr][criterion][keypoints]") {
  rf::testsupport::MatcherExecutionFixture matcher;
  rf::ScopedRuntimeContext runtime(nullptr, 0, &matcher.workspace);
  for (const auto& device : tensor_fixture::available_devices()) {
    const auto options = torch::TensorOptions().device(device);
    rf::DetectionConfig config;
    config.num_classes = 4;
    config.group_detr = 2;
    config.dec_layers = 2;
    config.keypoints_per_class = {2, 0, 1};
    config.aux_loss = true;
    config.two_stage = true;
    config.cls_loss_coef = 2;
    config.keypoint_l1_loss_coef = config.keypoint_findable_loss_coef =
        config.keypoint_visible_loss_coef = config.keypoint_nll_loss_coef = 1;
    rf::populate_default_detection_weights(config);
    const auto layer = [&] {
      rf::OutputLayer result;
      result.pred_logits = torch::zeros({1, 4, 4}, options).set_requires_grad(true);
      result.pred_boxes = torch::full({1, 4, 4}, .5, options).set_requires_grad(true);
      result.pred_keypoints = torch::zeros({1, 4, 6, rf::KeypointPredictionPacket::size}, options)
                                  .set_requires_grad(true);
      return result;
    };
    rf::ModelOutputs outputs{layer(), {layer()}, layer(), {}};
    auto targets = rf::testsupport::one_image_targets(
        torch::tensor({{.5F, .5F, .5F, .5F}, {.5F, .5F, .5F, .5F}}, options),
        torch::tensor({0, 2}, options.dtype(torch::kInt64)));
    targets.all_keypoints = torch::tensor(
        {{{.3F, .2F, 2.F}, {.6F, .7F, 1.F}}, {{.2F, .4F, 2.F}, {0.F, 0.F, 0.F}}}, options);
    targets.all_keypoint_counts = torch::tensor({2, 1}, options.dtype(torch::kInt64));
    auto losses = rf::detection_loss_terms(outputs, targets, config, true, false);
    for (const auto identity :
         {CriterionLayer{}, CriterionLayer::auxiliary(0), CriterionLayer::encoder()})
      for (const auto term : {CriterionTerm::keypoint_l1, CriterionTerm::keypoint_findable,
                              CriterionTerm::keypoint_visible, CriterionTerm::keypoint_nll}) {
        const rf::CriterionKey key{term, identity};
        REQUIRE(losses.contains(key));
        CHECK(torch::isfinite(losses.at(key)).item<bool>());
        CHECK(
            std::ranges::any_of(config.weights, [&](const auto& item) { return item.key == key; }));
      }
    torch::Tensor auxiliary_weighted;
    const auto total = rf::weighted_detection_loss(losses, config, device, &auxiliary_weighted);
    REQUIRE(auxiliary_weighted.defined());
    REQUIRE(losses.at({CriterionTerm::keypoint_l1}).item<float>() > 0.F);
    const auto main_weighted =
        losses.at({CriterionTerm::classification}) * config.cls_loss_coef +
        losses.at({CriterionTerm::l1}) * config.bbox_loss_coef +
        losses.at({CriterionTerm::giou}) * config.giou_loss_coef +
        losses.at({CriterionTerm::keypoint_l1}) + losses.at({CriterionTerm::keypoint_findable}) +
        losses.at({CriterionTerm::keypoint_visible}) + losses.at({CriterionTerm::keypoint_nll});
    CHECK(torch::allclose(total - auxiliary_weighted, main_weighted));
    total.backward();
    REQUIRE(outputs.aux_outputs.size() == 1);
    REQUIRE(outputs.enc_outputs.has_value());
    for (const auto* value : {&outputs.main, &outputs.aux_outputs.front(), &*outputs.enc_outputs}) {
      REQUIRE(value->pred_keypoints->grad().defined());
      CHECK(value->pred_keypoints->grad().abs().sum().item<float>() > 0.F);
    }
    auto doubled = rf::detection_loss_terms(outputs, targets, config, true, 8.0);
    rf::CriterionSchema::visit([&]<CriterionTerm Term>(rf::CriterionTermPolicy policy) {
      if (policy.domain != rf::CriterionDomain::Keypoints)
        return;
      for (const auto identity :
           {CriterionLayer{}, CriterionLayer::auxiliary(0), CriterionLayer::encoder()})
        CHECK(torch::allclose(doubled.at({Term, identity}) * 2, losses.at({Term, identity})));
    });
    for (const auto count : {0, 1}) {
      // The nonempty case selects the zero-joint class from the mixed schema.
      auto zero_targets = rf::testsupport::one_image_targets(
          torch::full({count, 4}, .5, options), torch::ones({count}, options.dtype(torch::kInt64)));
      zero_targets.all_keypoints = torch::zeros({count, 2, 3}, options);
      zero_targets.all_keypoint_counts = torch::zeros({count}, options.dtype(torch::kInt64));
      rf::ModelOutputs zero_outputs{layer(), {layer()}, layer(), {}};
      const auto zero_losses =
          rf::detection_loss_terms(zero_outputs, zero_targets, config, true, false);
      for (const auto identity :
           {CriterionLayer{}, CriterionLayer::auxiliary(0), CriterionLayer::encoder()})
        for (const auto term : {CriterionTerm::keypoint_l1, CriterionTerm::keypoint_findable,
                                CriterionTerm::keypoint_visible, CriterionTerm::keypoint_nll}) {
          const auto& value = zero_losses.at({term, identity});
          REQUIRE(value.requires_grad());
          CHECK(value.item<float>() == 0.F);
        }
      rf::weighted_detection_loss(zero_losses, config, device).backward();
      REQUIRE(zero_outputs.aux_outputs.size() == 1);
      REQUIRE(zero_outputs.enc_outputs.has_value());
      for (const auto* value :
           {&zero_outputs.main, &zero_outputs.aux_outputs.front(), &*zero_outputs.enc_outputs}) {
        REQUIRE(value->pred_keypoints->grad().defined());
        CHECK(value->pred_keypoints->grad().count_nonzero().item<int64_t>() == 0);
        REQUIRE(value->pred_boxes.grad().defined());
        REQUIRE(value->pred_logits.grad().defined());
      }
    }
  }
}

TEST_CASE(
    "Compact CUDA joint costs preserve padded offsets and the stock nonfinite matching domain",
    "[rfdetr][matcher][keypoints][gpu]") {
  MMLTK_SKIP_IF_NO_CUDA("CUDA unavailable; joint matcher coverage unverified");
  const torch::Device device(torch::kCUDA, 0);
  const rf::KeypointTensorLayout layout(std::vector<std::uint16_t>{2, 0, 1});
  rf::DetectionConfig config;
  config.keypoint_l1_loss_coef = .7;
  config.keypoint_findable_loss_coef = 1.1;
  config.keypoint_visible_loss_coef = .9;
  config.keypoint_nll_loss_coef = .5;
  const auto labels = torch::tensor({2, 0, 1, 0}, torch::kInt64);
  const auto targets = torch::tensor({{{.3F, .2F, 2.F}, {0.F, 0.F, 0.F}},
                                      {{.1F, .7F, 1.F}, {.2F, .1F, 2.F}},
                                      {{0.F, 0.F, 0.F}, {0.F, 0.F, 0.F}},
                                      {{.3F, .5F, 0.F}, {.1F, .4F, 0.F}}});
  const auto boxes = torch::full({4, 4}, .5);
  const auto offsets = torch::tensor({1, 0}, torch::kInt64),
             counts = torch::tensor({3, 1}, torch::kInt64),
             prefix = torch::tensor({0, 3}, torch::kInt64);
  for (int fault = 0; fault < 3; ++fault) {
    auto prediction =
        torch::sin(torch::arange(2 * 3 * 6 * 8, torch::kFloat32)).reshape({2, 3, 6, 8}) * .2;
    if (fault)
      prediction.index_put_(
          {0, 0, 0,
           static_cast<int64_t>(
               fault == 1
                   ? rf::KeypointPredictionPacket::index<^^rf::KeypointPrediction::findable_logit>()
                   : rf::KeypointPredictionPacket::index<^^rf::KeypointPrediction::log_l11>())},
          std::numeric_limits<float>::infinity());
    const auto terms = rf::keypoint_matching_cost(prediction, targets, labels,
                                                  boxes.select(1, 2) * boxes.select(1, 3), layout);
    const auto dense = rf::add_keypoint_matching_cost(torch::ones_like(terms.l1), terms, config);
    const auto expected =
        torch::cat({dense[0].narrow(1, 1, 3).flatten(), dense[1].narrow(1, 0, 1).flatten()});
    auto output = torch::ones({12}, torch::TensorOptions().device(device));
    rf::pairwise_keypoint_cost_cuda_add_(
        output, prediction.to(device), targets.to(device), labels.to(device), boxes.to(device),
        torch::tensor({2, 0, 1}, torch::kInt64).to(device), offsets.to(device), counts.to(device),
        prefix.to(device), 3, 3, 2, .7, 1.1, .9, .5);
    const auto actual = output.cpu();
    CHECK(torch::equal(torch::isfinite(actual), torch::isfinite(expected)));
    const auto valid = torch::isfinite(expected);
    CHECK(torch::allclose(actual.index({valid}), expected.index({valid}), 2e-5, 2e-6));
  }
}

TEST_CASE("Joint postprocessing keeps physical class selection and pinned uncertainty score fusion",
          "[rfdetr][postprocess][keypoints]") {
  catalog::OrderedClassCatalog names;
  names.names = {{"marker"}, {"object"}};
  names.keypoints =
      std::vector{catalog::ClassKeypointSchema{{"left", "right"}, {{0, 1}}, {1, 0}, {.1, .1}},
                  catalog::ClassKeypointSchema{}};
  auto layout = rf::native_training_class_layout(catalog::ClassCatalog(names));
  std::swap(layout.slots[0], layout.slots[2]);
  auto resolved = std::make_shared<rf::ResolvedClassLayout>(layout);
  for (const auto device : tensor_fixture::available_devices()) {
    rf::PostprocessLane lane(resolved);
    lane.Prepare(device);
    const auto options = torch::TensorOptions().device(device);
    const std::vector<std::uint16_t> counts{0, 0, 2};
    auto joints = torch::zeros({1, 2, 6, 8}, options);
    rf::KeypointPredictionPacket::select<^^rf::KeypointPrediction::x>(joints, -1).fill_(.25);
    rf::KeypointPredictionPacket::select<^^rf::KeypointPrediction::y>(joints, -1).fill_(.75);
    auto logits = torch::tensor({{{-10.F, 0.F, 2.F}, {-10.F, 0.F, 2.F}}}, options);
    const rf::OutputTensors output{logits, torch::full({1, 2, 4}, .5, options), {}, joints, counts};
    const auto selected = rf::select_output_batch_fixed_size(output, 100, 200, 4, false, &lane);
    REQUIRE(selected.keypoints);
    CHECK(selected.query_indices.cpu()
              .flatten()
              .to(torch::kInt64)
              .equal(torch::tensor({0, 1, 0, 1}, torch::kInt64)));
    CHECK(selected.labels.cpu().flatten().equal(torch::tensor({0, 0, 1, 1}, torch::kInt64)));
    CHECK(
        selected.keypoint_counts.cpu().flatten().equal(torch::tensor({2, 2, 0, 0}, torch::kInt32)));
    CHECK(Packet::select<^^rf::KeypointPrediction::log_l11>(*selected.keypoints, -1)
              .index({0, 0, 0})
              .item<float>() == Catch::Approx(-std::log(200.F)));
    CHECK(Packet::select<^^rf::KeypointPrediction::log_l22>(*selected.keypoints, -1)
              .index({0, 0, 0})
              .item<float>() == Catch::Approx(-std::log(100.F)));
    CHECK(Packet::select<^^rf::KeypointPrediction::x>(*selected.keypoints, -1)
              .index({0, 0, 0})
              .item<float>() == 50.F);
    CHECK(Packet::select<^^rf::KeypointPrediction::y>(*selected.keypoints, -1)
              .index({0, 0, 0})
              .item<float>() == 75.F);
    const double expected =
        1 / (1 + std::exp(-(std::log(1 / (1 + std::exp(-2.))) - .2 * std::log(2.))));
    CHECK(selected.scores[0][0].item<float>() == Catch::Approx(expected));
    CHECK(selected.scores[0][2].item<float>() == Catch::Approx(1. / 3));
    CHECK(torch::isnan(Packet::select<^^rf::KeypointPrediction::log_l11>(*selected.keypoints, -1)
                           .index({0, 2, 0}))
              .item<bool>());
  }
}

TEST_CASE("Selected keypoint precision follows anisotropic resize and crop Jacobians",
          "[rfdetr][postprocess][keypoints]") {
  const rf::KeypointPrediction raw{.25F, .75F, 0.F, 0.F, 0.F, .5F, 0.F, 0.F};
  const auto normalized = rf::decode_prediction_keypoint(raw);
  const auto covariance = rf::keypoint_covariance(normalized);
  CHECK(covariance[0] == Catch::Approx(1.25));
  CHECK(covariance[1] == Catch::Approx(-.5));
  CHECK(covariance[2] == Catch::Approx(1));
  const auto mapped = rf::map_prediction_keypoint(normalized, 200, 100, -20, 15);
  CHECK(mapped.x == Catch::Approx(30));
  CHECK(mapped.y == Catch::Approx(90));
  CHECK(mapped.confidence == Catch::Approx(.5));
  const auto transformed = rf::keypoint_covariance(mapped);
  CHECK(transformed[0] == Catch::Approx(covariance[0] * 200 * 200));
  CHECK(transformed[1] == Catch::Approx(covariance[1] * 200 * 100));
  CHECK(transformed[2] == Catch::Approx(covariance[2] * 100 * 100));
  for (const auto device : tensor_fixture::available_devices()) {
    auto packet = torch::zeros({1, 1, 1, static_cast<int64_t>(Packet::size)},
                               torch::TensorOptions().device(device));
    Packet::select<^^rf::KeypointPrediction::x>(packet, -1).fill_(raw.x);
    Packet::select<^^rf::KeypointPrediction::y>(packet, -1).fill_(raw.y);
    Packet::select<^^rf::KeypointPrediction::l21>(packet, -1).fill_(raw.l21);
    rf::map_prediction_keypoints_(packet, 200, 100, -20, 15);
    CHECK(Packet::select<^^rf::KeypointPrediction::x>(packet, -1).item<float>() ==
          Catch::Approx(mapped.x));
    CHECK(Packet::select<^^rf::KeypointPrediction::y>(packet, -1).item<float>() ==
          Catch::Approx(mapped.y));
    CHECK(Packet::select<^^rf::KeypointPrediction::log_l11>(packet, -1).item<float>() ==
          Catch::Approx(mapped.precision_cholesky[0]));
    CHECK(Packet::select<^^rf::KeypointPrediction::l21>(packet, -1).item<float>() ==
          Catch::Approx(mapped.precision_cholesky[1]));
    CHECK(Packet::select<^^rf::KeypointPrediction::log_l22>(packet, -1).item<float>() ==
          Catch::Approx(mapped.precision_cholesky[2]));
  }
  CHECK_THROWS(rf::map_prediction_keypoint(normalized, 0, 1));
  auto very_wide = normalized;
  very_wide.precision_cholesky = {-50, 0, -50};
  const auto wide = rf::keypoint_covariance(very_wide);
  CHECK(std::isinf(wide[0]));
  CHECK(wide[1] == 0.F);
  CHECK(std::isinf(wide[2]));
  auto invalid = normalized;
  invalid.precision_cholesky[1] = std::numeric_limits<float>::quiet_NaN();
  for (const auto value : rf::keypoint_covariance(invalid))
    CHECK(std::isnan(value));
}
