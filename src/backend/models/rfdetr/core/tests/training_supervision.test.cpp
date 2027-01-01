#include "layers/detail/decoder_attention.h"
#include "training_fixture.h"
#include "supervision/training_mask_loss.h"
#include "detection/detail/detection_sampling.h"
#include "backend/ml/torch/tests/tensor_fixture.h"
#include <torch/utils.h>
#include "model.h"
#include "backend/models/rfdetr/contract/preset_catalog.h"
#include "model_config_fixture.h"
// RF-DETR Match-Free mathematical and topology coverage.
#include <ATen/Context.h>
#include <ATen/cuda/CUDAContext.h>
#include <ATen/CPUGeneratorImpl.h>
#include <ATen/cuda/CUDAGeneratorImpl.h>
#include "runtime.h"
#include "matching/matcher_workspace.h"
#include "compilation/traced_loss_cache.h"
#include "common/system/numa_topology.h"
#include <cuda_runtime.h>
#include <cmath>
#include <array>
#include <cstring>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <optional>
#include <set>
#include <stdexcept>
#include <source_location>
#include <string>
#include <utility>
#include <vector>
#include "checkpoint_fixture_support/checkpoint_fixture_support.h"
#include "test_support/gpu/cuda_test_utils.hpp"
#include "detection/detail/detection_geometry.h"
#include "detection_ops.h"
#include "layers/detail/modules_technical.h"
#include "postprocess.h"
#include "supervision/training_supervision.h"
#include "backend/ml/cuda/torch_autocast_scope.h"
#include <torch/types.h>
#include <torch/serialize.h>
#include "backend/models/rfdetr/augmentation/spatial_erasure.h"
using mmltk::backend::models::rfdetr::CriterionTerm;

namespace {
namespace tensor_fixture = mmltk::backend::ml::testsupport;
constexpr char kSupervisionTags[] = "[model][rfdetr][training_supervision]";
using mmltk::backend::ml::testsupport::independent_leaf;
namespace rfdetr = mmltk::backend::models::rfdetr;
using namespace torch::indexing;

std::vector<int64_t> int64_values(const torch::Tensor& tensor) {
  const auto host = tensor.reshape({-1}).to(torch::kCPU).contiguous();
  if (host.scalar_type() != torch::kInt64) {
    throw std::runtime_error("expected an Int64 tensor in supervision test");
  }
  const auto count = static_cast<std::size_t>(host.numel());
  const auto* values = host.data_ptr<int64_t>();
  return {values, values + count};
}

rfdetr::NativeRfDetrConfig match_free_config(
    rfdetr::ModelTask task = rfdetr::ModelTask::Detection) {
  rfdetr::NativeRfDetrConfig config;
  config.task = task;
  config.num_classes = 3;
  config.num_queries = 3;
  config.num_select = 3;
  config.dec_layers = 1;
  config.group_detr = 1;
  config.hidden_dim = 2;
  config.aux_loss = false;
  config.two_stage = false;
  config.focal_alpha = 0.25;
  config.set_cost_class = 2.0;
  config.set_cost_bbox = 5.0;
  config.set_cost_giou = 2.0;
  config.training_supervision.assignment = rfdetr::TrainAssignmentKind::MatchFree;
  return config;
}

rfdetr::NativeRfDetrConfig denoising_config(int64_t object_classes = 3) {
  auto config = match_free_config();
  config.num_classes = static_cast<int>(object_classes + 1);
  config.num_queries = 4;
  config.num_select = 4;
  config.hidden_dim = 4;
  config.training_supervision.assignment = rfdetr::TrainAssignmentKind::Hungarian;
  config.training_supervision.denoising.enabled = true;
  config.training_supervision.denoising.groups = 2;
  config.training_supervision.denoising.label_noise_ratio = 0.5F;
  config.training_supervision.denoising.center_noise_scale = 0.4F;
  config.training_supervision.denoising.size_noise_scale = 0.4F;
  return config;
}

rfdetr::NativeRfDetrConfig mask_denoising_config() {
  auto config = denoising_config();
  config.task = rfdetr::ModelTask::Segmentation;
  config.aux_loss = true;
  config.dec_layers = 2;
  return config;
}

rfdetr::NativeRfDetrConfig production_detection_config() {
  auto config = rfdetr::test_support::small_first_preset_config(rfdetr::ModelTask::Detection);
  return config;
}

rfdetr::NativeRfDetrConfig production_denoising_config(const rfdetr::TrainAssignmentKind assignment,
                                                       const bool bbox_reparam,
                                                       const bool segmentation = false) {
  auto config = production_detection_config();
  config.task = (segmentation) ? rfdetr::ModelTask::Segmentation : rfdetr::ModelTask::Detection;
  config.group_detr = 1;
  config.dec_layers = 1;
  config.aux_loss = false;
  config.two_stage = segmentation;
  config.bbox_reparam = bbox_reparam;
  config.training_supervision.assignment = assignment;
  config.training_supervision.denoising.enabled = true;
  config.training_supervision.denoising.groups = 2;
  return config;
}

void set_parameter(rfdetr::TrainingSupervisionImpl& supervision, const std::string& name,
                   const torch::Tensor& value) {
  auto parameters = supervision.named_parameters(true);
  auto* destination = parameters.find(name);
  REQUIRE(destination != nullptr);
  torch::NoGradGuard no_grad;
  destination->copy_(value);
}

void install_oracle_projections(rfdetr::TrainingSupervisionImpl& supervision) {
  set_parameter(supervision, "ground_truth_mlp.linear1.weight",
                torch::tensor({{1.0F, -0.5F, 0.2F, 0.3F, -0.1F, 0.4F},
                               {-0.25F, 0.75F, -0.3F, 0.1F, 0.5F, 0.2F}}));
  set_parameter(supervision, "ground_truth_mlp.linear1.bias", torch::tensor({0.1F, 0.2F}));
  set_parameter(supervision, "ground_truth_mlp.linear2.weight",
                torch::tensor({{0.8F, -0.2F}, {0.3F, 0.7F}}));
  set_parameter(supervision, "ground_truth_mlp.linear2.bias", torch::tensor({0.05F, -0.1F}));
  set_parameter(supervision, "query_mlp.linear1.weight", torch::eye(2));
  set_parameter(supervision, "query_mlp.linear1.bias", torch::zeros({2}));
  set_parameter(supervision, "query_mlp.linear2.weight", torch::eye(2));
  set_parameter(supervision, "query_mlp.linear2.bias", torch::zeros({2}));
  set_parameter(supervision, "query_projection.weight", torch::eye(2));
  set_parameter(supervision, "key_projection.weight", torch::eye(2));
}

rfdetr::PreparedTargets one_image_targets(const torch::Tensor& boxes, const torch::Tensor& labels) {
  auto targets = rfdetr::testsupport::one_image_targets(boxes, labels);
  const auto integer_options = torch::TensorOptions().dtype(torch::kInt64).device(labels.device());
  targets.target_offsets = torch::tensor({0}, integer_options);
  targets.target_counts = torch::tensor({labels.size(0)}, integer_options);
  return targets;
}

torch::Tensor oracle_features() {
  return torch::tensor({{{{0.8F, 0.1F}, {0.2F, 0.9F}, {0.4F, 0.3F}}}});
}

rfdetr::PreparedTargets oracle_targets() {
  return one_image_targets(torch::tensor({{0.5F, 0.5F, 0.2F, 0.25F}}),
                           torch::tensor({1}, torch::kInt64));
}

void require_mask_nan(const rfdetr::TrainingLoss& loss, bool nonfinite,
                      std::source_location site = std::source_location::current()) {
  INFO(site.file_name() << ':' << site.line());
  REQUIRE(torch::isnan(loss.mask_ce).item<bool>() == nonfinite);
  REQUIRE(torch::isnan(loss.mask_dice).item<bool>() == nonfinite);
}

rfdetr::PreparedTargets batched_targets(const std::vector<torch::Tensor>& boxes,
                                        const std::vector<torch::Tensor>& labels,
                                        int64_t resolved_queries = 4) {
  REQUIRE(boxes.size() == labels.size());
  rfdetr::PreparedTargets targets;
  targets.resolved_query_count = resolved_queries;
  targets.batch_size = boxes.size();
  int64_t offset = 0;
  for (std::size_t index = 0; index < boxes.size(); ++index) {
    targets.offsets.push_back(offset);
    targets.counts.push_back(labels[index].size(0));
    offset += labels[index].size(0);
  }
  const auto device = labels.empty() ? torch::Device(torch::kCPU) : labels.front().device();
  const auto float_options = torch::TensorOptions().dtype(torch::kFloat32).device(device);
  const auto integer_options = torch::TensorOptions().dtype(torch::kInt64).device(device);
  targets.all_boxes = offset == 0 ? torch::zeros({0, 4}, float_options) : torch::cat(boxes, 0);
  targets.all_labels = offset == 0 ? torch::zeros({0}, integer_options) : torch::cat(labels, 0);
  targets.target_offsets = torch::tensor(targets.offsets, integer_options);
  targets.target_counts = torch::tensor(targets.counts, integer_options);
  return targets;
}

rfdetr::DetectionConfig detection_config(const rfdetr::NativeRfDetrConfig& model) {
  auto config = rfdetr::testsupport::detection_fixture_base(model);
  config.sum_group_losses = model.sum_group_losses;
  config.use_varifocal_loss = model.use_varifocal_loss;
  config.use_position_supervised_loss = model.use_position_supervised_loss;
  rfdetr::populate_default_detection_weights(config);
  return config;
}

void require_layer_equal(const rfdetr::OutputLayer& lhs, const rfdetr::OutputLayer& rhs) {
  REQUIRE(torch::equal(lhs.pred_logits, rhs.pred_logits));
  REQUIRE(torch::equal(lhs.pred_boxes, rhs.pred_boxes));
  REQUIRE(lhs.pred_masks.has_value() == rhs.pred_masks.has_value());
  if (lhs.pred_masks) {
    REQUIRE(torch::equal(*lhs.pred_masks, *rhs.pred_masks));
  }
}

void require_float32(const std::initializer_list<torch::Tensor> tensors) {
  for (const auto& tensor : tensors) {
    REQUIRE(tensor.scalar_type() == torch::kFloat32);
  }
}

void require_finite_gradients(const std::initializer_list<torch::Tensor> tensors) {
  for (const auto& tensor : tensors) {
    tensor_fixture::require_finite_gradient(tensor);
  }
}

void retain_captured_output_gradients(rfdetr::ModelOutputs& outputs) {
  outputs.for_each_layer([](rfdetr::CriterionLayer, rfdetr::OutputLayer& layer) {
    REQUIRE(layer.query_features.has_value());
    REQUIRE(layer.query_layout.has_value());
    REQUIRE(layer.query_layout->groups > 0);
    REQUIRE(layer.query_layout->queries_per_group > 0);
    REQUIRE(layer.query_layout->total_queries() == layer.pred_logits.size(1));
    REQUIRE(layer.query_features->size(0) == layer.pred_logits.size(0));
    REQUIRE(layer.query_features->size(1) == layer.query_layout->groups);
    REQUIRE(layer.query_features->size(2) == layer.query_layout->queries_per_group);
    layer.pred_logits.retain_grad();
    layer.pred_boxes.retain_grad();
    layer.query_features->retain_grad();
  });
}

std::vector<std::string> output_gradient_evidence(const rfdetr::ModelOutputs& outputs,
                                                  const bool require_zero) {
  std::vector<std::string> names;
  outputs.for_each_layer([&](rfdetr::CriterionLayer identity, const rfdetr::OutputLayer& layer) {
    using enum rfdetr::CriterionLayer::Kind;
    const auto prefix = identity.kind() == Main      ? "main"
                        : identity.kind() == Encoder ? "encoder"
                                                     : "aux." + std::to_string(identity.index());
    const auto append = [&](const torch::Tensor& tensor, const char* suffix, bool expect_zero) {
      tensor_fixture::require_finite_gradient(tensor);
      if (expect_zero) {
        REQUIRE(tensor.grad().abs().sum().item<float>() == 0.0F);
      } else {
        REQUIRE(tensor.grad().abs().sum().item<float>() > 0.0F);
      }
      names.push_back(prefix + suffix);
    };
    append(layer.pred_logits, ".pred_logits", false);
    append(layer.pred_boxes, ".pred_boxes", require_zero);
    REQUIRE(layer.query_features.has_value());
    append(*layer.query_features, ".query_features", require_zero);
  });
  return names;
}

bool selected_model_gradient_family(const std::string& name, const bool include_encoder) {
  return name.starts_with("training_supervision.") || name.starts_with("class_embed.") ||
         name.starts_with("bbox_embed.") ||
         (include_encoder && (name.starts_with("transformer.enc_out_class_embed.") ||
                              name.starts_with("transformer.enc_out_bbox_embed.")));
}

std::vector<std::string> selected_model_gradient_evidence(rfdetr::NativeRfDetrModel& module,
                                                          const bool include_encoder,
                                                          const bool require_zero) {
  std::vector<std::string> expected;
  std::vector<std::string> defined;
  for (const auto& parameter : module.named_parameters(true)) {
    if (!selected_model_gradient_family(parameter.key(), include_encoder)) {
      continue;
    }
    expected.push_back(parameter.key());
    if (!parameter.value().grad().defined()) {
      continue;
    }
    REQUIRE(torch::isfinite(parameter.value().grad()).all().item<bool>());
    if (require_zero && parameter.key().find("class_embed") == std::string::npos) {
      REQUIRE(parameter.value().grad().abs().sum().item<float>() == 0.0F);
    }
    defined.push_back(parameter.key());
  }
  REQUIRE_FALSE(expected.empty());
  REQUIRE(defined == expected);
  return defined;
}

std::vector<std::string> ordered_defined_trainable_gradients(rfdetr::NativeRfDetrModel& module) {
  std::vector<std::string> names;
  for (const auto& parameter : module.named_parameters(true)) {
    if (parameter.value().requires_grad() && parameter.value().grad().defined()) {
      names.push_back(parameter.key());
    }
  }
  return names;
}

rfdetr::OutputLayer oracle_layer(const torch::Tensor& features) {
  rfdetr::OutputLayer layer;
  layer.pred_logits =
      torch::tensor({{{0.4F, -0.7F, 0.2F}, {-0.1F, 0.8F, -0.3F}, {0.6F, 0.1F, -0.5F}}},
                    torch::TensorOptions().dtype(torch::kFloat32))
          .set_requires_grad(true);
  layer.pred_boxes =
      torch::tensor(
          {{{0.45F, 0.55F, 0.2F, 0.3F}, {0.2F, 0.25F, 0.15F, 0.1F}, {0.7F, 0.65F, 0.25F, 0.2F}}},
          torch::TensorOptions().dtype(torch::kFloat32))
          .set_requires_grad(true);
  layer.query_features = features;
  layer.query_layout = rfdetr::SupervisedQueryLayout{1, 3};
  return layer;
}

rfdetr::ModelOutputs oracle_outputs(const torch::Tensor& features) {
  rfdetr::ModelOutputs outputs;
  outputs.main = oracle_layer(features);
  return outputs;
}

torch::Tensor dense_group_attention(torch::nn::MultiheadAttention& attention,
                                    const torch::Tensor& target, const torch::Tensor& position,
                                    const std::vector<int64_t>& group_widths,
                                    bool allow_dn_to_ordinary) {
  const int64_t total = target.size(1);
  auto mask =
      torch::full({total, total}, -std::numeric_limits<float>::infinity(), target.options());
  int64_t offset = 0;
  for (const auto width : group_widths) {
    mask.index_put_({Slice(offset, offset + width), Slice(offset, offset + width)}, 0.0F);
    offset += width;
  }
  if (allow_dn_to_ordinary && group_widths.size() > 1) {
    const int64_t ordinary = group_widths.front();
    mask.index_put_({Slice(ordinary, total), Slice(0, ordinary)}, 0.0F);
  }
  const auto q = (target + position).transpose(0, 1);
  const auto v = target.transpose(0, 1);
  return std::get<0>(attention->forward(q, q, v, {}, false, mask)).transpose(0, 1);
}

TEST_CASE("test_sparse_masks_share_erasure_after_geometry_and_donor_composition",
          kSupervisionTags) {
  MMLTK_SKIP_IF_NO_CUDA("CUDA device unavailable; GPU coverage remains unverified");
  const auto floats = torch::TensorOptions().dtype(torch::kFloat32).device(torch::kCUDA);
  const auto integers = floats.dtype(torch::kInt64);
  const std::array<rfdetr::AugmentationSpatialErasure, 4U> erasures{
    rfdetr::AugmentationSpatialErasure{.x1 = 0.5F, .y1 = 0.5F, .rectangular = 1U},
    rfdetr::AugmentationSpatialErasure{.x1 = 0.5F, .y1 = 0.5F, .rectangular = 1U},
    rfdetr::AugmentationSpatialErasure{.dropout_probability = 1.0F},
    rfdetr::AugmentationSpatialErasure{},
  };
  auto bytes = torch::empty({4, static_cast<int64_t>(sizeof(erasures.front()))},
                            torch::TensorOptions().dtype(torch::kUInt8));
  std::memcpy(bytes.data_ptr<std::uint8_t>(), erasures.data(), sizeof(erasures));
  auto transforms = torch::tensor({1.F, 0.F, 0.F, 0.F, 1.F, 0.F}, floats).repeat({4, 1});
  transforms.index_put_({3, 2}, -0.5F);
  auto occluder_transforms = torch::tensor({1.F, 0.F, 0.F, 0.F, 1.F, 0.F}, floats).repeat({4, 1});
  const rfdetr::PackedTargetMasks masks{torch::full({4, 1}, 0xFFFF, integers),
                                        4,
                                        4,
                                        transforms,
                                        torch::tensor({1, -1, -1, -1}, integers),
                                        occluder_transforms,
                                        bytes.to(torch::kCUDA)};
  const auto points =
      torch::tensor({0.125F, 0.125F, 0.375F, 0.375F, 0.625F, 0.125F, 0.125F, 0.625F, 1.0F, 1.0F},
                    floats)
          .view({1, 5, 2});
  const auto sampled =
      rfdetr::sample_target_masks(masks, torch::arange(4, integers), points, "erasure test");
  const auto expected = torch::tensor({0.F, 0.F, 0.F, 0.F, 0.F, 0.F, 0.F, 1.F, 1.F, 1.F,
                                       0.F, 0.F, 0.F, 0.F, 0.F, 0.F, 0.F, 1.F, 0.F, 1.F},
                                      floats)
                            .view({4, 5});
  REQUIRE(torch::equal(sampled, expected));
  auto invalid = masks;
  invalid.erasure = bytes;
  REQUIRE_THROWS(
      rfdetr::sample_target_masks(invalid, torch::arange(4, integers), points, "invalid erasure"));
  const auto empty =
      rfdetr::sample_target_masks(masks, torch::empty({0}, integers), points, "empty erasure");
  CHECK(empty.numel() == 0);
}

TEST_CASE("test_geometry_preserves_consumer_policies_and_batch_isolation", kSupervisionTags) {
  const auto malformed = torch::tensor({{0.5F, 0.5F, -0.2F, -0.4F}});
  const auto criterion = rfdetr::box_cxcywh_to_xyxy(malformed, rfdetr::BoxExtentPolicy::Preserve);
  const auto nonnegative_extent = rfdetr::box_cxcywh_to_xyxy(malformed);
  REQUIRE(criterion.index({0, 0}).item<float>() > criterion.index({0, 2}).item<float>());
  REQUIRE(nonnegative_extent.index({0, 0}).item<float>() ==
          nonnegative_extent.index({0, 2}).item<float>());
  const auto lhs = torch::tensor({{{0.0F, 0.0F, 1.0F, 1.0F}}, {{10.0F, 10.0F, 11.0F, 11.0F}}});
  const auto rhs = torch::tensor({{{0.0F, 0.0F, 1.0F, 1.0F}}, {{10.0F, 10.0F, 11.0F, 11.0F}}});
  const auto giou = rfdetr::batched_pairwise_generalized_box_iou(lhs, rhs);
  REQUIRE(giou.sizes().vec() == std::vector<int64_t>{2, 1, 1});
  REQUIRE(torch::allclose(giou, torch::ones_like(giou)));
  rfdetr::OutputTensors postprocess_input;
  postprocess_input.pred_logits = torch::tensor({{{10.0F}}});
  postprocess_input.pred_boxes = malformed.unsqueeze(0);
  const auto postprocessed =
      rfdetr::postprocess_output_batch_fixed_size(postprocess_input, 100, 200, 1);
  REQUIRE(postprocessed.counts[0].item<int64_t>() == 1);
  const auto postprocessed_box = postprocessed.boxes[0];
  REQUIRE(torch::allclose(postprocessed_box, torch::tensor({{120.F, 70.F, 80.F, 30.F}})));
  REQUIRE(postprocessed_box.index({0, 0}).item<float>() >
          postprocessed_box.index({0, 2}).item<float>());
  REQUIRE(postprocessed_box.index({0, 1}).item<float>() >
          postprocessed_box.index({0, 3}).item<float>());
  rfdetr::ModelOutputs criterion_outputs;
  criterion_outputs.main.pred_logits = torch::tensor({{{10.0F, -10.0F, -10.0F}}});
  criterion_outputs.main.pred_boxes = malformed.unsqueeze(0);
  auto criterion_targets =
      one_image_targets(torch::tensor({{0.8F, 0.5F, 0.2F, 0.4F}}),
                        torch::tensor({0}, torch::TensorOptions().dtype(torch::kInt64)));
  auto criterion_config = detection_config(match_free_config());
  criterion_config.aux_loss = false;
  criterion_config.two_stage = false;
  const auto losses = rfdetr::detection_loss_terms(criterion_outputs, criterion_targets,
                                                   criterion_config, true, 1.0);
  const auto target_xyxy =
      rfdetr::box_cxcywh_to_xyxy(criterion_targets.all_boxes, rfdetr::BoxExtentPolicy::Preserve);
  const auto preserve_expected =
      1.0F - rfdetr::aligned_generalized_box_iou(criterion, target_xyxy).index({0});
  const auto clamp_expected =
      1.0F - rfdetr::aligned_generalized_box_iou(nonnegative_extent, target_xyxy).index({0});
  REQUIRE_FALSE(torch::allclose(losses.at({CriterionTerm::giou}), preserve_expected));
  REQUIRE(torch::allclose(losses.at({CriterionTerm::giou}), clamp_expected));
}

TEST_CASE("test_gathered_ground_truth_affinity_matches_explicit_one_hot_and_sqrt_d",
          kSupervisionTags) {
  auto config = match_free_config();
  rfdetr::TrainingSupervisionImpl supervision(config, config.num_classes - 1);
  supervision.initialize(17);
  install_oracle_projections(supervision);
  const auto labels = torch::tensor({{0, 1}}, torch::TensorOptions().dtype(torch::kInt64));
  const auto boxes = torch::tensor({{{0.5F, 0.5F, 0.2F, 0.3F}, {0.2F, 0.3F, 0.1F, 0.15F}}});
  const auto valid = torch::ones({1, 2}, torch::TensorOptions().dtype(torch::kBool));
  const auto features = oracle_features();
  const auto result = supervision.correspondence(labels, boxes, valid, features);
  const auto one_hot = torch::eye(2).index({labels});
  const auto input = torch::cat({one_hot, boxes}, -1);
  const auto parameters = supervision.named_parameters(true);
  const auto gt_hidden = torch::relu(
      torch::matmul(input, parameters["ground_truth_mlp.linear1.weight"].transpose(0, 1)) +
      parameters["ground_truth_mlp.linear1.bias"]);
  const auto gt =
      torch::matmul(gt_hidden, parameters["ground_truth_mlp.linear2.weight"].transpose(0, 1)) +
      parameters["ground_truth_mlp.linear2.bias"];
  const auto query_hidden = torch::relu(features);
  const auto expected =
      torch::softmax(torch::einsum("bmd,bgnd->bgmn", {gt, query_hidden}) / std::sqrt(2.0), -1);
  REQUIRE(torch::allclose(result.dense, expected, 1.0e-6, 1.0e-6));
}

TEST_CASE("test_rectangular_supervision_retains_404_targets_with_300_queries", kSupervisionTags) {
  auto config = match_free_config();
  config.num_queries = 300;
  config.num_select = 300;
  config.training_supervision.denoising.enabled = true;
  config.training_supervision.denoising.groups = 2;
  rfdetr::TrainingSupervisionImpl supervision(config, config.num_classes - 1);
  supervision.initialize(404);
  const auto integers = torch::TensorOptions().dtype(torch::kInt64);
  const auto targets = batched_targets({torch::full({404, 4}, 0.2F), torch::zeros({0, 4})},
                                       {torch::zeros({404}, integers), torch::zeros({0}, integers)},
                                       config.num_queries);
  rfdetr::ModelOutputs outputs;
  auto& layer = outputs.main;
  layer.pred_logits = torch::zeros({2, 300, config.num_classes}).set_requires_grad(true);
  layer.pred_boxes = torch::full({2, 300, 4}, 0.3F).set_requires_grad(true);
  layer.query_features = torch::ones({2, 1, 300, config.hidden_dim}).set_requires_grad(true);
  layer.query_layout = rfdetr::SupervisedQueryLayout{1, 300};
  const auto labels = torch::zeros({2, 404}, integers);
  const auto boxes = torch::full({2, 404, 4}, 0.2F);
  auto valid = torch::ones({2, 404}, integers.dtype(torch::kBool));
  valid.index_put_({1}, false);
  const auto correspondence =
      supervision.correspondence(labels, boxes, valid, *layer.query_features);
  REQUIRE(correspondence.dense.sizes().vec() == std::vector<int64_t>{2, 1, 404, 300});
  REQUIRE(torch::allclose(correspondence.dense.index({0}).sum(-1), torch::ones({1, 404})));
  REQUIRE(correspondence.sparse_normalized.index({1}).abs().sum().item<float>() == 0.0F);
  const auto loss = supervision.loss(outputs, targets, {torch::tensor(404.0F)}, true);
  REQUIRE_FALSE(loss.main.mask_ce.defined());
  REQUIRE_FALSE(loss.main.mask_dice.defined());
  REQUIRE(torch::allclose(loss.main.classification + loss.main.box + loss.main.giou, loss.total));
  REQUIRE(loss.main.box.requires_grad());
  REQUIRE(loss.main.giou.requires_grad());
  REQUIRE(torch::isfinite(loss.total).item<bool>());
  loss.total.backward();
  require_finite_gradients({layer.pred_logits, layer.pred_boxes, *layer.query_features});
  REQUIRE(layer.pred_logits.grad().index({1}).abs().sum().item<float>() > 0.0F);
  REQUIRE(layer.pred_boxes.grad().index({1}).abs().sum().item<float>() == 0.0F);
  const auto dn = supervision.prepare_denoising(targets, {404, 0, 0, 0}, torch::Device(torch::kCPU),
                                                torch::kFloat32);
  REQUIRE(dn.has_value());
  REQUIRE(dn->layout.ordinary.queries_per_group == 300);
  REQUIRE(dn->layout.denoising_queries_per_group == 404);
  REQUIRE(dn->content.sizes().vec() == std::vector<int64_t>{2, 808, config.hidden_dim});
  REQUIRE(dn->valid_slots.index({0}).sum().item<int64_t>() == 808);
  REQUIRE(dn->valid_slots.index({1}).sum().item<int64_t>() == 0);
  REQUIRE(torch::equal(dn->target_indices.index({0, 1}), torch::arange(404, integers)));
  const auto retained_content = dn->content.clone();
  const auto smaller =
      batched_targets({torch::full({1, 4}, 0.2F)}, {torch::zeros({1}, integers)}, 300);
  REQUIRE(
      supervision
          .prepare_denoising(smaller, {404, 0, 0, 1}, torch::Device(torch::kCPU), torch::kFloat32)
          .has_value());
  REQUIRE(torch::equal(dn->content, retained_content));
}

TEST_CASE("test_scg_excludes_inactive_columns_handles_ties_and_keeps_selected_gradients_live",
          kSupervisionTags) {
  auto dense = torch::tensor({{{{0.60F, 0.40F, 0.0F}, {0.30F, 0.70F, 0.0F}, {0.25F, 0.34F, 0.0F}}}})
                   .set_requires_grad(true);
  const auto valid = torch::ones({1, 3}, torch::TensorOptions().dtype(torch::kBool));
  const auto sparse = rfdetr::sparse_match_free_correspondence(dense, valid, 0.5F);
  REQUIRE(sparse.index({0, 0, Slice(), 2}).abs().sum().item<float>() == 0.0F);
  REQUIRE(sparse.index({0, 0, 0}).sum().item<float>() == 1.0F);
  REQUIRE(sparse.index({0, 0, 2}).sum().item<float>() == 0.0F);
  (sparse.index({0, 0, 0}) * torch::tensor({1.0F, 2.0F, 3.0F})).sum().backward();
  REQUIRE(dense.grad().index({0, 0, 0, 0}).abs().item<float>() > 0.0F);
  const auto tied = torch::tensor({{{{0.5F, 0.5F, 0.0F}}}});
  const auto tied_sparse = rfdetr::sparse_match_free_correspondence(
      tied, torch::ones({1, 1}, torch::TensorOptions().dtype(torch::kBool)), 0.99F);
  REQUIRE(tied_sparse.index({0, 0, 0, 0}).item<float>() > 0.0F);
  REQUIRE(tied_sparse.index({0, 0, 0, 1}).item<float>() == 0.0F);
}

TEST_CASE("test_complete_focal_cost_and_both_objectives_keep_prediction_and_probe_gradients",
          kSupervisionTags) {
  auto config = match_free_config();
  rfdetr::TrainingSupervisionImpl supervision(config, config.num_classes - 1);
  supervision.initialize(31);
  install_oracle_projections(supervision);
  auto features = oracle_features().set_requires_grad(true);
  auto outputs = oracle_outputs(features);
  const auto targets = oracle_targets();
  const auto result = supervision.loss(outputs, targets, {torch::tensor(1.0F)}, true);
  REQUIRE(result.total.item<float>() >= 0.0F);
  REQUIRE(torch::allclose(result.total, result.classification + result.box + result.giou));
  result.total.backward();
  REQUIRE(outputs.main.pred_logits.grad().abs().sum().item<float>() > 0.0F);
  REQUIRE(outputs.main.pred_boxes.grad().abs().sum().item<float>() > 0.0F);
  REQUIRE(features.grad().abs().sum().item<float>() > 0.0F);
  const auto supervision_parameters = supervision.named_parameters(true);
  for (const auto& parameter : supervision_parameters) {
    tensor_fixture::require_finite_gradient(parameter.value());
    REQUIRE(parameter.value().grad().abs().sum().item<float>() > 0.0F);
  }
  REQUIRE(supervision_parameters.find("value_projection.weight") == nullptr);
}

TEST_CASE("test_focal_broadcast_cost_sums_every_channel_and_places_coefficients_once",
          kSupervisionTags) {
  auto config = match_free_config();
  config.training_supervision.match_free.correspondence_weight = 0.7F;
  config.training_supervision.match_free.query_weight = 1.3F;
  rfdetr::TrainingSupervisionImpl supervision(config, config.num_classes - 1);
  supervision.initialize(37);
  install_oracle_projections(supervision);
  const auto features = oracle_features();
  auto layer = oracle_layer(features);
  const auto labels = torch::tensor({{1}}, torch::TensorOptions().dtype(torch::kInt64));
  const auto boxes = torch::tensor({{{0.5F, 0.5F, 0.2F, 0.25F}}});
  const auto valid = torch::ones({1, 1}, torch::TensorOptions().dtype(torch::kBool));
  const auto costs = supervision.broadcast_cost(labels, boxes, valid, layer);
  const auto logits = layer.pred_logits.index({0, 0});
  const auto probabilities = logits.sigmoid();
  const auto negatives =
      (1.0F - config.focal_alpha) * probabilities.square() * torch::softplus(logits);
  const auto positive = config.focal_alpha * (1.0F - probabilities.index({1})).square() *
                        torch::softplus(-logits.index({1}));
  const auto expected_classification =
      config.set_cost_class * (negatives.sum() + positive - negatives.index({1}));
  REQUIRE(torch::allclose(costs.classification.index({0, 0, 0, 0}), expected_classification));
  REQUIRE(costs.total.min().item<float>() >= 0.0F);
  const auto correspondence = supervision.correspondence(labels, boxes, valid, features);
  const auto expected = (config.training_supervision.match_free.correspondence_weight *
                             (correspondence.dense * costs.total).sum() +
                         config.training_supervision.match_free.query_weight *
                             (correspondence.sparse_normalized * costs.total).sum());
  rfdetr::ModelOutputs outputs;
  outputs.main = std::move(layer);
  const auto targets = one_image_targets(boxes.squeeze(0), labels.squeeze(0));
  const auto actual = supervision.loss(outputs, targets, {torch::tensor(1.0F)}, true);
  REQUIRE(torch::allclose(actual.total, expected, 1.0e-5, 1.0e-5));
}

TEST_CASE("test_layer_group_and_device_target_reductions_follow_declared_gating",
          kSupervisionTags) {
  auto one_group_config = match_free_config();
  rfdetr::TrainingSupervisionImpl one_group(one_group_config, one_group_config.num_classes - 1);
  one_group.initialize(41);
  install_oracle_projections(one_group);
  const auto features = oracle_features();
  auto one_outputs = oracle_outputs(features);
  one_outputs.aux_outputs = {oracle_layer(features)};
  one_outputs.enc_outputs = oracle_layer(features);
  const auto targets = oracle_targets();
  const auto baseline =
      one_group.loss(one_outputs, targets, {torch::tensor(1.0F)}, true).total.detach();
  const auto doubled_normalizer =
      one_group.loss(one_outputs, targets, {torch::tensor(2.0F)}, true).total.detach();
  REQUIRE(torch::allclose(doubled_normalizer * 2.0F, baseline));
  auto final_only = one_group.loss(one_outputs, targets, {torch::tensor(1.0F)}, true);
  final_only.total.backward();
  REQUIRE_FALSE(one_outputs.aux_outputs.front().pred_logits.grad().defined());
  REQUIRE_FALSE(one_outputs.enc_outputs->pred_logits.grad().defined());
  auto layered_config = one_group_config;
  layered_config.aux_loss = true;
  layered_config.two_stage = true;
  // CLEANUP-IGNORE: Layered and grouped numerical oracles require separate initialized supervision owners before shared oracle-projection installation.
  rfdetr::TrainingSupervisionImpl layered(layered_config, layered_config.num_classes - 1);
  layered.initialize(41);
  install_oracle_projections(layered);
  auto layered_outputs = oracle_outputs(features);
  layered_outputs.aux_outputs = {oracle_layer(features), oracle_layer(features)};
  layered_outputs.enc_outputs = oracle_layer(features);
  const auto layered_result = layered.loss(layered_outputs, targets, {torch::tensor(1.0F)}, true);
  const auto layered_loss = layered_result.total.detach();
  REQUIRE(torch::allclose(layered_loss, baseline * 4.0F, 1.0e-5, 1.0e-5));
  layered_result.total.backward();
  REQUIRE(layered_outputs.main.pred_logits.grad().defined());
  for (const auto& auxiliary : layered_outputs.aux_outputs) {
    REQUIRE(auxiliary.pred_logits.grad().defined());
    REQUIRE(auxiliary.pred_boxes.grad().defined());
  }
  REQUIRE(layered_outputs.enc_outputs->pred_logits.grad().defined());
  REQUIRE(layered_outputs.enc_outputs->pred_boxes.grad().defined());
  auto grouped_config = one_group_config;
  grouped_config.group_detr = 2;
  // CLEANUP-IGNORE: Layered and grouped numerical oracles require separate initialized supervision owners before shared oracle-projection installation.
  rfdetr::TrainingSupervisionImpl grouped(grouped_config, grouped_config.num_classes - 1);
  grouped.initialize(41);
  install_oracle_projections(grouped);
  auto grouped_outputs = oracle_outputs(features.repeat({1, 2, 1, 1}));
  grouped_outputs.main.pred_logits = grouped_outputs.main.pred_logits.repeat({1, 2, 1});
  grouped_outputs.main.pred_boxes = grouped_outputs.main.pred_boxes.repeat({1, 2, 1});
  grouped_outputs.main.query_layout = rfdetr::SupervisedQueryLayout{2, 3};
  const auto grouped_loss =
      grouped.loss(grouped_outputs, targets, {torch::tensor(1.0F)}, true).total.detach();
  REQUIRE(torch::allclose(grouped_loss, baseline, 1.0e-5, 1.0e-5));
  auto summed_group_config = grouped_config;
  summed_group_config.sum_group_losses = true;
  rfdetr::TrainingSupervisionImpl summed_groups(summed_group_config,
                                                summed_group_config.num_classes - 1);
  summed_groups.initialize(41);
  install_oracle_projections(summed_groups);
  const auto summed_group_loss =
      summed_groups.loss(grouped_outputs, targets, {torch::tensor(1.0F)}, true).total.detach();
  REQUIRE(torch::allclose(summed_group_loss, baseline * 2.0F, 1.0e-5, 1.0e-5));
  auto validation_outputs = oracle_outputs(features);
  const auto validation_loss =
      grouped.loss(validation_outputs, targets, {torch::tensor(1.0F)}, false).total.detach();
  REQUIRE(torch::allclose(validation_loss, baseline, 1.0e-5, 1.0e-5));
}

TEST_CASE("test_complete_match_free_loss_is_fp32_inside_cuda_autocast", kSupervisionTags) {
  // CLEANUP-IGNORE: CUDA eligibility and model construction establish separate autocast and timing-owner tests with different seeds.
  MMLTK_SKIP_IF_NO_CUDA("CUDA device unavailable; GPU coverage remains unverified");
  auto config = match_free_config();
  rfdetr::TrainingSupervisionImpl supervision(config, config.num_classes - 1);
  supervision.initialize(43);
  // CLEANUP-IGNORE: The shared oracle projection and CUDA placement operations apply to independent numerical and timing fixtures.
  install_oracle_projections(supervision);
  supervision.to(torch::Device(torch::kCUDA));
  const auto labels =
      torch::tensor({{1}}, torch::TensorOptions().dtype(torch::kInt64).device(torch::kCUDA));
  const auto boxes =
      torch::tensor({{{0.5F, 0.5F, 0.2F, 0.25F}}},
                    torch::TensorOptions().dtype(torch::kFloat32).device(torch::kCUDA));
  const auto valid =
      torch::ones({1, 1}, torch::TensorOptions().dtype(torch::kBool).device(torch::kCUDA));
  const auto features =
      torch::ones({1, 1, 3, 2}, torch::TensorOptions().dtype(torch::kFloat16).device(torch::kCUDA))
          .set_requires_grad(true);
  auto layer = oracle_layer(features);
  layer.pred_logits =
      layer.pred_logits.detach().to(torch::kCUDA, torch::kFloat16).set_requires_grad(true);
  layer.pred_boxes =
      layer.pred_boxes.detach().to(torch::kCUDA, torch::kFloat16).set_requires_grad(true);
  std::optional<mmltk::backend::ml::cuda::TorchAutocastScope> autocast;
  autocast.emplace(true, torch::kFloat16);
  const auto correspondence = supervision.correspondence(labels, boxes, valid, features);
  const auto costs = supervision.broadcast_cost(labels, boxes, valid, layer);
  rfdetr::ModelOutputs outputs;
  outputs.main = layer;
  const auto targets = one_image_targets(boxes.squeeze(0), labels.squeeze(0));
  const auto loss =
      supervision.loss(outputs, targets, {torch::tensor(1.0F, boxes.options())}, true);
  require_float32({correspondence.dense, correspondence.sparse_normalized, costs.classification,
                   costs.box, costs.giou, costs.total});
  REQUIRE(costs.total.sizes().vec() == std::vector<int64_t>{1, 1, 1, 3});
  require_float32({loss.total, loss.classification, loss.box, loss.giou, loss.correspondence});
  const auto alpha = config.training_supervision.match_free.correspondence_weight;
  const auto beta = config.training_supervision.match_free.query_weight;
  const auto expected = alpha * (correspondence.dense * costs.total).sum() +
                        beta * (correspondence.sparse_normalized * costs.total).sum();
  REQUIRE(torch::allclose(loss.total, expected, 1.0e-5, 1.0e-5));
  REQUIRE(torch::allclose(loss.correspondence, alpha * (correspondence.dense * costs.total).sum(),
                          1.0e-5, 1.0e-5));
  REQUIRE(torch::allclose(loss.total - loss.correspondence,
                          beta * (correspondence.sparse_normalized * costs.total).sum(), 1.0e-5,
                          1.0e-5));
  autocast.reset();
  loss.total.backward();
  require_finite_gradients({layer.pred_logits, layer.pred_boxes, features});
  for (const auto& parameter : supervision.named_parameters(true)) {
    tensor_fixture::require_finite_gradient(parameter.value());
  }
}

TEST_CASE("test_timing_leases_are_explicit_bounded_and_harvested_once", kSupervisionTags) {
  auto disabled_config = match_free_config();
  rfdetr::TrainingSupervisionImpl disabled(disabled_config, disabled_config.num_classes - 1);
  disabled.initialize(45);
  install_oracle_projections(disabled);
  disabled.configure_timing({torch::Device(torch::kCPU), 1, false});
  const auto disabled_features = torch::ones({1, 1, 3, 2});
  auto disabled_outputs = oracle_outputs(disabled_features);
  const auto disabled_targets = oracle_targets();
  static_cast<void>(disabled.loss(disabled_outputs, disabled_targets, {torch::tensor(1.0F)}, true));
  const auto disabled_handoff = disabled.harvest_timing();
  REQUIRE(disabled_handoff.completed_leases == 0);
  REQUIRE(disabled_handoff.outstanding_leases == 0);
  // CLEANUP-IGNORE: CUDA eligibility and model construction establish separate autocast and timing-owner tests with different seeds.
  MMLTK_SKIP_IF_NO_CUDA("CUDA device unavailable; GPU coverage remains unverified");
  auto config = match_free_config();
  rfdetr::TrainingSupervisionImpl supervision(config, config.num_classes - 1);
  supervision.initialize(45);
  // CLEANUP-IGNORE: The shared oracle projection and CUDA placement operations apply to independent numerical and timing fixtures.
  install_oracle_projections(supervision);
  supervision.to(torch::Device(torch::kCUDA));
  const auto features =
      torch::ones({1, 1, 3, 2}, torch::TensorOptions().dtype(torch::kFloat32).device(torch::kCUDA));
  auto outputs = oracle_outputs(features);
  rfdetr::testsupport::move_required_output_tensors(outputs.main, torch::Device(torch::kCUDA));
  const auto labels =
      torch::tensor({1}, torch::TensorOptions().dtype(torch::kInt64).device(torch::kCUDA));
  const auto boxes =
      torch::tensor({{0.5F, 0.5F, 0.2F, 0.25F}},
                    torch::TensorOptions().dtype(torch::kFloat32).device(torch::kCUDA));
  const auto targets = one_image_targets(boxes, labels);
  const auto normalizer = rfdetr::DeviceLossNormalizer{torch::tensor(1.0F, boxes.options())};
  supervision.configure_timing({features.device(), 2, true});
  const auto record_match_free_step = [&] {
    supervision.begin_supervised_step_timing();
    supervision.begin_criterion_timing();
    static_cast<void>(supervision.loss(outputs, targets, normalizer, true));
    supervision.end_criterion_timing();
    supervision.end_supervised_step_timing();
  };
  record_match_free_step();
  record_match_free_step();
  REQUIRE_THROWS(supervision.begin_supervised_step_timing());
  REQUIRE_THROWS(supervision.configure_timing({features.device(), 1, true}));
  const auto first_handoff = supervision.harvest_timing();
  REQUIRE(first_handoff.completed_leases + first_handoff.outstanding_leases == 14);
  static_cast<void>(cudaDeviceSynchronize());
  const auto completed_handoff = supervision.harvest_timing();
  REQUIRE(first_handoff.completed_leases + completed_handoff.completed_leases == 14);
  REQUIRE(completed_handoff.outstanding_leases == 0);
  const auto repeated_handoff = supervision.harvest_timing();
  REQUIRE(repeated_handoff.completed_leases == 0);
  REQUIRE(repeated_handoff.outstanding_leases == 0);
  supervision.configure_timing({features.device(), 1, true});
  record_match_free_step();
  static_cast<void>(cudaDeviceSynchronize());
  const auto reused_handoff = supervision.harvest_timing();
  REQUIRE(reused_handoff.completed_leases == 7);
  REQUIRE(reused_handoff.outstanding_leases == 0);
  auto mask_config = config;
  mask_config.task = rfdetr::ModelTask::Segmentation;
  mask_config.aux_loss = true;
  mask_config.two_stage = true;
  mask_config.dec_layers = 2;
  rfdetr::TrainingSupervisionImpl masks(mask_config, 2);
  masks.initialize(45);
  masks.to(features.device());
  masks.configure_timing({features.device(), 2, true});
  auto mask_outputs = outputs;
  mask_outputs.main.sparse_pred_masks =
      rfdetr::SparsePredMasks{torch::ones({1, 2, 1, 2}, boxes.options()).set_requires_grad(true),
                              torch::ones({1, 3, 2}, boxes.options()).set_requires_grad(true),
                              torch::zeros({1}, boxes.options()).set_requires_grad(true)};
  mask_outputs.aux_outputs = {mask_outputs.main};
  mask_outputs.enc_outputs = mask_outputs.main;
  auto mask_targets = targets;
  mask_targets.packed_masks =
      rfdetr::PackedTargetMasks{torch::ones({1, 1}, labels.options()), 1, 2};
  std::array<rfdetr::TrainingLoss, 2> mask_losses;
  for (auto& loss : mask_losses) {
    masks.begin_supervised_step_timing();
    masks.begin_criterion_timing();
    loss = masks.loss(mask_outputs, mask_targets, normalizer, true);
    masks.end_criterion_timing();
    masks.end_supervised_step_timing();
  }
  REQUIRE_THROWS(masks.begin_supervised_step_timing());
  for (const auto& loss : mask_losses)
    loss.total.backward();
  static_cast<void>(cudaDeviceSynchronize());
  const auto mask_handoff = masks.harvest_timing();
  REQUIRE(mask_handoff.completed_leases == 36);
  REQUIRE(mask_handoff.outstanding_leases == 0);
  REQUIRE(masks.harvest_timing().completed_leases == 0);
  auto dn_config = production_denoising_config(rfdetr::TrainAssignmentKind::Hungarian, true);
  dn_config.dec_layers = 2;
  dn_config.aux_loss = true;
  dn_config.two_stage = true;
  torch::manual_seed(46);
  rfdetr::NativeRfDetrModel dn_model(
      dn_config, rfdetr::testsupport::synthetic_training_layout(dn_config.num_classes - 1));
  auto& dn_owner = (dn_model);
  dn_owner.initialize_training_supervision(46);
  rfdetr::testsupport::configure_cuda_training_model(dn_owner);
  dn_owner.configure_supervision_timing({torch::Device(torch::kCUDA), 1, true});
  const auto dn_float_options = torch::TensorOptions().dtype(torch::kFloat32).device(torch::kCUDA);
  const auto dn_integer_options = torch::TensorOptions().dtype(torch::kInt64).device(torch::kCUDA);
  const auto dn_targets =
      batched_targets({torch::tensor({{0.5F, 0.5F, 0.2F, 0.25F}}, dn_float_options)},
                      {torch::tensor({1}, dn_integer_options)}, dn_config.num_queries);
  const auto dn_image = torch::zeros({3, 64, 64}, dn_float_options);
  const auto finish_timed_dn_loss = [&](auto& owner, const auto& step_outputs) {
    owner.begin_criterion_timing();
    static_cast<void>(owner.supervision_loss(step_outputs, dn_targets,
                                             {torch::tensor(1.0F, dn_float_options)}, true));
    owner.end_criterion_timing();
    owner.end_supervised_step_timing();
  };
  const auto record_dn_step = [&](const std::uint64_t batch_sequence) {
    dn_owner.begin_supervised_step_timing();
    const auto dn_outputs = dn_owner.forward_with_denoising(
        rfdetr::nested_tensor_from_tensor_list({dn_image}), dn_targets, {46, 1, 0, batch_sequence});
    REQUIRE(dn_outputs.denoising.has_value());
    REQUIRE(dn_outputs.denoising->aux_outputs.size() == 1);
    REQUIRE(dn_outputs.enc_outputs.has_value());
    finish_timed_dn_loss(dn_owner, dn_outputs);
  };
  record_dn_step(1);
  const auto complete_dn_handoff = [&] {
    REQUIRE_THROWS(dn_owner.begin_supervised_step_timing());
    static_cast<void>(cudaDeviceSynchronize());
    const auto handoff = dn_owner.harvest_supervision_timing();
    REQUIRE(handoff.completed_leases == 5);
    REQUIRE(handoff.outstanding_leases == 0);
  };
  complete_dn_handoff();
  record_dn_step(2);
  complete_dn_handoff();
  auto combined_config = production_denoising_config(rfdetr::TrainAssignmentKind::MatchFree, true);
  torch::manual_seed(47);
  rfdetr::NativeRfDetrModel combined_model(
      combined_config,
      rfdetr::testsupport::synthetic_training_layout(combined_config.num_classes - 1));
  auto& combined_owner = (combined_model);
  combined_owner.initialize_training_supervision(47);
  rfdetr::testsupport::configure_cuda_training_model(combined_owner);
  combined_owner.configure_supervision_timing({torch::Device(torch::kCUDA), 1, true});
  combined_owner.begin_supervised_step_timing();
  const auto combined_outputs = combined_owner.forward_with_denoising(
      rfdetr::nested_tensor_from_tensor_list({dn_image.clone()}), dn_targets, {47, 1, 0, 1});
  finish_timed_dn_loss(combined_owner, combined_outputs);
  REQUIRE_THROWS(combined_owner.begin_supervised_step_timing());
  static_cast<void>(cudaDeviceSynchronize());
  const auto combined_handoff = combined_owner.harvest_supervision_timing();
  REQUIRE(combined_handoff.completed_leases == 10);
  REQUIRE(combined_handoff.outstanding_leases == 0);
  dn_owner.configure_supervision_timing({torch::Device(torch::kCUDA), 1, false});
  const auto untimed_outputs = dn_owner.forward_with_denoising(
      rfdetr::nested_tensor_from_tensor_list({dn_image}), dn_targets, {46, 1, 0, 3});
  static_cast<void>(dn_owner.supervision_loss(untimed_outputs, dn_targets,
                                              {torch::tensor(1.0F, dn_float_options)}, true));
  const auto untimed_handoff = dn_owner.harvest_supervision_timing();
  REQUIRE(untimed_handoff.completed_leases == 0);
  REQUIRE(untimed_handoff.outstanding_leases == 0);
  dn_owner.configure_supervision_timing({torch::Device(torch::kCUDA), 1, true});
  auto invalid_device_targets = dn_targets;
  invalid_device_targets.all_boxes = invalid_device_targets.all_boxes.to(torch::kCPU);
  invalid_device_targets.all_labels = invalid_device_targets.all_labels.to(torch::kCPU);
  REQUIRE_THROWS(dn_owner.forward_with_denoising(rfdetr::nested_tensor_from_tensor_list({dn_image}),
                                                 invalid_device_targets, {46, 1, 0, 4}));
  static_cast<void>(cudaDeviceSynchronize());
  const auto failed_prepare_handoff = dn_owner.harvest_supervision_timing();
  REQUIRE(failed_prepare_handoff.completed_leases == 1);
  REQUIRE(failed_prepare_handoff.outstanding_leases == 0);
}

TEST_CASE("test_empty_and_retained_graphs_are_finite_and_independent", kSupervisionTags) {
  auto config = match_free_config();
  rfdetr::TrainingSupervisionImpl supervision(config, config.num_classes - 1);
  supervision.initialize(47);
  install_oracle_projections(supervision);
  auto first_features = torch::rand({1, 1, 3, 2}).set_requires_grad(true);
  auto first = oracle_outputs(first_features);
  auto targets = one_image_targets(torch::tensor({{0.5F, 0.5F, 0.2F, 0.2F}}),
                                   torch::tensor({0}, torch::TensorOptions().dtype(torch::kInt64)));
  auto first_loss = supervision.loss(first, targets, {torch::tensor(1.0F)}, true).total;
  auto second_features = torch::rand({1, 1, 3, 2}).set_requires_grad(true);
  auto second = oracle_outputs(second_features);
  second.main.pred_logits = second.main.pred_logits.narrow(1, 0, 2);
  second.main.pred_boxes = second.main.pred_boxes.narrow(1, 0, 2);
  second.main.query_features = second_features.narrow(2, 0, 2);
  second.main.query_layout = rfdetr::SupervisedQueryLayout{1, 2};
  auto second_loss = supervision.loss(second, targets, {torch::tensor(1.0F)}, true).total;
  // CLEANUP-IGNORE: Distinct empty-target supervision paths independently construct their expected batch and exercise their own loss owner.
  const auto empty_targets = batched_targets(
      {torch::zeros({0, 4})}, {torch::zeros({0}, torch::TensorOptions().dtype(torch::kInt64))});
  // CLEANUP-IGNORE: Different empty-target contracts explicitly require finite loss before opposite zero and positive-value expectations.
  const auto empty = supervision.loss(second, empty_targets, {torch::tensor(0.0F)}, true);
  REQUIRE(torch::isfinite(empty.total).item<bool>());
  REQUIRE(empty.total.item<float>() > 0.0F);
  second_loss.backward();
  first_loss.backward();
  REQUIRE(first_features.grad().defined());
  REQUIRE(second_features.grad().defined());
}

TEST_CASE("test_production_match_free_boundary_captures_layers_and_empty_gradient_anchors",
          kSupervisionTags) {
  const auto run_case = [](const bool include_auxiliary_and_encoder) {
    auto config = production_detection_config();
    config.group_detr = 1;
    config.dec_layers = include_auxiliary_and_encoder ? 4 : 2;
    config.aux_loss = include_auxiliary_and_encoder;
    config.two_stage = include_auxiliary_and_encoder;
    config.training_supervision.assignment = rfdetr::TrainAssignmentKind::MatchFree;
    torch::manual_seed(include_auxiliary_and_encoder ? 71 : 67);
    // CLEANUP-IGNORE: Each test constructs and trains its own model with a different denoising configuration and seed; the alias is only a local name for that owner.
    rfdetr::NativeRfDetrModel model(
        config, rfdetr::testsupport::synthetic_training_layout(config.num_classes - 1));
    auto& owner = (model);
    owner.train(true);
    owner.initialize_training_supervision(0xabcdefULL);
    const auto image = torch::rand({3, 64, 64});
    auto nonempty_outputs =
        owner.forward_for_match_free(rfdetr::nested_tensor_from_tensor_list({image}));
    REQUIRE(nonempty_outputs.aux_outputs.size() == (include_auxiliary_and_encoder ? 3U : 0U));
    REQUIRE(nonempty_outputs.enc_outputs.has_value() == include_auxiliary_and_encoder);
    retain_captured_output_gradients(nonempty_outputs);
    const auto targets =
        one_image_targets(torch::tensor({{0.5F, 0.5F, 0.25F, 0.25F}}),
                          torch::tensor({0}, torch::TensorOptions().dtype(torch::kInt64)));
    const auto nonempty_loss =
        owner.supervision_loss(nonempty_outputs, targets, {torch::tensor(1.0F)}, true);
    REQUIRE(torch::isfinite(nonempty_loss.total).item<bool>());
    nonempty_loss.total.backward();
    const auto nonempty_output_gradients = output_gradient_evidence(nonempty_outputs, false);
    const auto nonempty_model_gradients =
        selected_model_gradient_evidence(owner, include_auxiliary_and_encoder, false);
    const auto nonempty_optimizer_inventory = ordered_defined_trainable_gradients(owner);
    for (auto& parameter : owner.parameters(true)) {
      parameter.mutable_grad() = torch::Tensor();
    }
    auto empty_outputs =
        owner.forward_for_match_free(rfdetr::nested_tensor_from_tensor_list({image.clone()}));
    // CLEANUP-IGNORE: Empty-target execution and inactive supervision independently compare auxiliary output shape before different gradient and feature checks.
    REQUIRE(empty_outputs.aux_outputs.size() == nonempty_outputs.aux_outputs.size());
    REQUIRE(empty_outputs.enc_outputs.has_value() == nonempty_outputs.enc_outputs.has_value());
    retain_captured_output_gradients(empty_outputs);
    const auto empty_targets = batched_targets(
        {torch::zeros({0, 4})}, {torch::zeros({0}, torch::TensorOptions().dtype(torch::kInt64))},
        config.num_queries);
    const auto empty_loss =
        owner.supervision_loss(empty_outputs, empty_targets, {torch::tensor(0.0F)}, true);
    REQUIRE(torch::isfinite(empty_loss.total).item<bool>());
    REQUIRE(empty_loss.total.item<float>() > 0.0F);
    empty_loss.total.backward();
    const auto empty_output_gradients = output_gradient_evidence(empty_outputs, true);
    const auto empty_model_gradients =
        selected_model_gradient_evidence(owner, include_auxiliary_and_encoder, true);
    const auto empty_optimizer_inventory = ordered_defined_trainable_gradients(owner);
    REQUIRE(empty_output_gradients == nonempty_output_gradients);
    REQUIRE(empty_model_gradients == nonempty_model_gradients);
    REQUIRE(empty_optimizer_inventory == nonempty_optimizer_inventory);
  };
  run_case(false);
  run_case(true);
}

TEST_CASE("test_mixed_empty_images_add_background_without_padded_target_contribution",
          kSupervisionTags) {
  auto config = match_free_config();
  rfdetr::TrainingSupervisionImpl supervision(config, config.num_classes - 1);
  supervision.initialize(53);
  install_oracle_projections(supervision);
  const auto single_features = oracle_features();
  auto single = oracle_outputs(single_features);
  const auto single_targets = oracle_targets();
  const auto logits = single.main.pred_logits.detach();
  const auto background =
      config.set_cost_class *
      ((1.0 - config.focal_alpha) * logits.sigmoid().square() * torch::softplus(logits)).sum();
  const auto expected =
      supervision.loss(single, single_targets, {torch::tensor(1.0F)}, true).total.detach() +
      background;
  auto mixed = oracle_outputs(single_features.repeat({2, 1, 1, 1}));
  mixed.main.pred_logits = mixed.main.pred_logits.repeat({2, 1, 1});
  mixed.main.pred_boxes = mixed.main.pred_boxes.repeat({2, 1, 1});
  mixed.main.query_features = single_features.repeat({2, 1, 1, 1}).clone().set_requires_grad(true);
  auto mixed_targets =
      batched_targets({torch::tensor({{0.5F, 0.5F, 0.2F, 0.25F}}),
                       torch::tensor({{std::numeric_limits<float>::quiet_NaN(),
                                       std::numeric_limits<float>::infinity(), -1.0F, -2.0F}})},
                      {torch::tensor({1}, torch::TensorOptions().dtype(torch::kInt64)),
                       torch::tensor({99}, torch::TensorOptions().dtype(torch::kInt64))});
  mixed_targets.counts[1] = 0;
  mixed_targets.target_counts.index_put_({1}, 0);
  mixed_targets.all_boxes = mixed_targets.all_boxes.detach().set_requires_grad(true);
  const auto actual = supervision.loss(mixed, mixed_targets, {torch::tensor(1.0F)}, true).total;
  REQUIRE(torch::isfinite(actual).item<bool>());
  REQUIRE(torch::allclose(actual.detach(), expected, 1.0e-5, 1.0e-5));
  actual.backward();
  require_finite_gradients({mixed_targets.all_boxes});
  REQUIRE(mixed_targets.all_boxes.grad().index({1}).abs().sum().item<float>() == 0.0F);
  REQUIRE(mixed.main.query_features->grad().index({1}).abs().sum().item<float>() == 0.0F);
}

TEST_CASE("test_conditional_model_construction_preserves_rng_and_default_state_topology",
          kSupervisionTags) {
  auto inactive_config = rfdetr::native_config_from_preset(rfdetr::model_presets().front());
  inactive_config.aux_loss = false;
  inactive_config.two_stage = false;
  inactive_config.task = rfdetr::ModelTask::Detection;
  auto active_config = inactive_config;
  active_config.training_supervision.assignment = rfdetr::TrainAssignmentKind::MatchFree;
  active_config.training_supervision.denoising.enabled = true;
  torch::manual_seed(101);
  rfdetr::NativeRfDetrModel inactive(
      inactive_config,
      rfdetr::testsupport::synthetic_training_layout(inactive_config.num_classes - 1));
  const auto inactive_rng = at::detail::getDefaultCPUGenerator().get_state().clone();
  torch::manual_seed(101);
  rfdetr::NativeRfDetrModel active(
      active_config, rfdetr::testsupport::synthetic_training_layout(active_config.num_classes - 1));
  const auto active_rng = at::detail::getDefaultCPUGenerator().get_state().clone();
  REQUIRE(torch::equal(inactive_rng, active_rng));
  const auto inactive_parameters = inactive.named_parameters(true);
  const auto active_parameters = active.named_parameters(true);
  std::set<std::string> inactive_parameter_names;
  std::set<std::string> active_ordinary_parameter_names;
  for (const auto& parameter : inactive_parameters) {
    inactive_parameter_names.emplace(parameter.key());
    REQUIRE_FALSE(parameter.key().starts_with("training_supervision."));
    const auto* enabled_parameter = active_parameters.find(parameter.key());
    REQUIRE(enabled_parameter != nullptr);
    REQUIRE(torch::equal(parameter.value(), *enabled_parameter));
  }
  for (const auto& parameter : active_parameters) {
    if (!parameter.key().starts_with("training_supervision.")) {
      active_ordinary_parameter_names.emplace(parameter.key());
    }
  }
  REQUIRE(active_ordinary_parameter_names == inactive_parameter_names);
  const auto inactive_buffers = inactive.named_buffers(true);
  const auto active_buffers = active.named_buffers(true);
  std::set<std::string> inactive_buffer_names;
  std::set<std::string> active_ordinary_buffer_names;
  for (const auto& buffer : inactive_buffers) {
    inactive_buffer_names.emplace(buffer.key());
    REQUIRE_FALSE(buffer.key().starts_with("training_supervision."));
    // CLEANUP-IGNORE: Named buffers and isolated supervision parameters are independent equality oracles with distinct inventories.
    const auto* enabled_buffer = active_buffers.find(buffer.key());
    REQUIRE(enabled_buffer != nullptr);
    REQUIRE(torch::equal(buffer.value(), *enabled_buffer));
  }
  for (const auto& buffer : active_buffers) {
    if (!buffer.key().starts_with("training_supervision.")) {
      active_ordinary_buffer_names.emplace(buffer.key());
    }
  }
  REQUIRE(active_ordinary_buffer_names == inactive_buffer_names);
  bool saw_supervision_parameter = false;
  for (const auto& parameter : active_parameters) {
    if (parameter.key().starts_with("training_supervision.")) {
      saw_supervision_parameter = true;
      REQUIRE_FALSE(parameter.key().find("value_projection") != std::string::npos);
    }
  }
  REQUIRE(saw_supervision_parameter);
  auto& inactive_owner = (inactive);
  auto& active_owner = (active);
  inactive_owner.eval();
  active_owner.eval();
  torch::NoGradGuard no_grad;
  const auto image = torch::zeros({3, 64, 64});
  // CLEANUP-IGNORE: Separate denoising configurations independently compare their forward results with the existing layer oracle; the matched prefix omits distinct output-contract assertions.
  const auto inactive_outputs =
      inactive_owner.forward(rfdetr::nested_tensor_from_tensor_list({image}), false);
  const auto active_outputs =
      active_owner.forward(rfdetr::nested_tensor_from_tensor_list({image.clone()}), false);
  require_layer_equal(inactive_outputs.main, active_outputs.main);
  // CLEANUP-IGNORE: Empty-target execution and inactive supervision independently compare auxiliary output shape before different gradient and feature checks.
  REQUIRE(inactive_outputs.aux_outputs.size() == active_outputs.aux_outputs.size());
  REQUIRE(inactive_outputs.enc_outputs.has_value() == active_outputs.enc_outputs.has_value());
  REQUIRE_FALSE(inactive_outputs.main.query_features.has_value());
  REQUIRE_FALSE(active_outputs.main.query_features.has_value());
  const auto targets =
      one_image_targets(torch::tensor({{0.5F, 0.5F, 0.25F, 0.25F}}),
                        torch::tensor({0}, torch::TensorOptions().dtype(torch::kInt64)));
  const auto retained_config = detection_config(inactive_config);
  const auto inactive_matches =
      rfdetr::matcher_indices(inactive_outputs, targets, retained_config, false);
  const auto active_matches =
      rfdetr::matcher_indices(active_outputs, targets, retained_config, false);
  REQUIRE(inactive_matches.size() == active_matches.size());
  for (std::size_t index = 0; index < inactive_matches.size(); ++index) {
    REQUIRE(torch::equal(inactive_matches[index].first, active_matches[index].first));
    REQUIRE(torch::equal(inactive_matches[index].second, active_matches[index].second));
  }
  const auto inactive_losses =
      rfdetr::detection_loss_terms(inactive_outputs, targets, retained_config, false, 1.0);
  const auto active_losses =
      rfdetr::detection_loss_terms(active_outputs, targets, retained_config, false, 1.0);
  REQUIRE(inactive_losses.size() == active_losses.size());
  inactive_losses.for_each([&](rfdetr::CriterionKey key, const torch::Tensor& value) {
    REQUIRE(active_losses.contains(key));
    REQUIRE(torch::equal(value, active_losses.at(key)));
  });
}

TEST_CASE("test_dn_endpoint_transform_mapping_padding_and_one_class_behavior", kSupervisionTags) {
  auto config = denoising_config();
  config.training_supervision.denoising.label_noise_ratio = 1.0F;
  rfdetr::TrainingSupervisionImpl supervision(config, config.num_classes - 1);
  supervision.initialize(101);
  const auto boxes = std::vector<torch::Tensor>{
    torch::tensor({{0.02F, 0.98F, 0.2F, 0.4F}, {0.5F, 0.5F, 0.1F, 0.2F}}), torch::zeros({0, 4})};
  const auto labels =
      std::vector<torch::Tensor>{torch::tensor({0, 2}, torch::TensorOptions().dtype(torch::kInt64)),
                                 torch::zeros({0}, torch::TensorOptions().dtype(torch::kInt64))};
  const auto targets = batched_targets(boxes, labels);
  const std::vector<int64_t> slot_shape{2, 2, 2};
  rfdetr::DenoisingVariates variates;
  variates.center = torch::tensor({0.0F, 1.0F}).view({1, 1, 1, 2}).expand({2, 2, 2, 2}).clone();
  variates.size = torch::tensor({0.0F, 1.0F}).view({1, 1, 1, 2}).expand({2, 2, 2, 2}).clone();
  variates.label_flip = torch::zeros(slot_shape);
  variates.other_label =
      torch::tensor({0, 1, 1, 0, 0, 1, 1, 0}, torch::TensorOptions().dtype(torch::kInt64))
          .view(slot_shape);
  const auto prepared = supervision.prepare_denoising(
      targets, {9, 3, 2, 7}, torch::Device(torch::kCPU), torch::kFloat32, &variates);
  REQUIRE(prepared.has_value());
  REQUIRE(prepared->layout.ordinary.total_queries() == 4);
  REQUIRE(prepared->layout.denoising_queries() == 4);
  REQUIRE(prepared->content.sizes().vec() == std::vector<int64_t>{2, 4, 4});
  REQUIRE(prepared->normalized_references.sizes().vec() == std::vector<int64_t>{2, 4, 4});
  const auto transformed = rfdetr::transform_denoising_targets(
      prepared->original_labels, prepared->original_boxes, prepared->valid_slots,
      config.num_classes - 1, config.training_supervision.denoising, variates);
  const auto expanded_extents = prepared->original_boxes.slice(-1, 2, 4);
  const auto sampled_bounds =
      expanded_extents * (0.5F * config.training_supervision.denoising.center_noise_scale);
  const auto valid_coordinates = prepared->valid_slots.unsqueeze(-1).expand_as(sampled_bounds);
  REQUIRE((transformed.center_offsets.abs().index({valid_coordinates}) <
           sampled_bounds.index({valid_coordinates}))
              .all()
              .item<bool>());
  REQUIRE(transformed.extent_scales.min().item<float>() >=
          1.0F - config.training_supervision.denoising.size_noise_scale);
  REQUIRE(transformed.extent_scales.max().item<float>() <=
          std::nextafter(1.0F + config.training_supervision.denoising.size_noise_scale,
                         std::numeric_limits<float>::infinity()));
  REQUIRE(prepared->valid_slots.index({0}).all().item<bool>());
  REQUIRE_FALSE(prepared->valid_slots.index({1}).any().item<bool>());
  REQUIRE(int64_values(prepared->target_indices.index({0, 0})) == std::vector<int64_t>{0, 1});
  REQUIRE(int64_values(prepared->target_indices.index({0, 1})) == std::vector<int64_t>{0, 1});
  REQUIRE((prepared->target_indices.index({1}) == -1).all().item<bool>());
  REQUIRE(prepared->layout.denoising_key_padding.index({1, 0, 0}).item<bool>() == false);
  REQUIRE(prepared->layout.denoising_key_padding.index({1, 0, 1}).item<bool>());
  REQUIRE(prepared->content.index({1}).abs().sum().item<float>() == 0.0F);
  auto sentinel_attention =
      torch::nn::MultiheadAttention(torch::nn::MultiheadAttentionOptions(4, 2).dropout(0.0));
  const auto decoder_target = torch::cat({torch::zeros({2, 4, 4}), prepared->content}, 1);
  const auto sentinel_output = rfdetr::isolated_group_self_attention(
      sentinel_attention, decoder_target, torch::zeros_like(decoder_target), prepared->layout);
  REQUIRE(torch::isfinite(sentinel_output).all().item<bool>());
  const auto source_extent = boxes[0].index({0, Slice(2, 4)});
  const auto center_bound =
      source_extent * (0.5F * config.training_supervision.denoising.center_noise_scale);
  const auto actual_offset =
      prepared->normalized_references.index({0, 0, Slice(0, 2)}) - boxes[0].index({0, Slice(0, 2)});
  REQUIRE(actual_offset.index({0}).item<float>() > -center_bound.index({0}).item<float>());
  REQUIRE(actual_offset.index({1}).item<float>() < center_bound.index({1}).item<float>());
  const auto second_bound = boxes[0].index({1, Slice(2, 4)}) *
                            (0.5F * config.training_supervision.denoising.center_noise_scale);
  REQUIRE(transformed.center_offsets.index({0, 0, 1, 0}).item<float>() ==
          -std::nextafter(second_bound.index({0}).item<float>(), 0.0F));
  REQUIRE(transformed.center_offsets.index({0, 0, 1, 1}).item<float>() ==
          std::nextafter(second_bound.index({1}).item<float>(), 0.0F));
  const auto expected_extent =
      boxes[0].index({1, Slice(2, 4)}) *
      torch::tensor({1.0F - config.training_supervision.denoising.size_noise_scale,
                     1.0F + config.training_supervision.denoising.size_noise_scale});
  REQUIRE(
      torch::allclose(prepared->normalized_references.index({0, 1, Slice(2, 4)}), expected_extent));
  REQUIRE(prepared->normalized_references.min().item<float>() >= 0.0F);
  REQUIRE(prepared->normalized_references.max().item<float>() <= 1.0F);
  REQUIRE(torch::allclose(prepared->original_boxes.index({0, 0}), boxes[0]));
  REQUIRE(torch::equal(prepared->original_labels.index({0, 0}), labels[0]));
  REQUIRE(int64_values(transformed.labels.index({0, 0})) == std::vector<int64_t>{1, 1});
  REQUIRE(int64_values(transformed.labels.index({0, 1})) == std::vector<int64_t>{2, 0});
  REQUIRE(transformed.labels.max().item<int64_t>() < config.num_classes - 1);
  REQUIRE(prepared->original_labels.index({0, 0, 0}).item<int64_t>() == 0);
  REQUIRE(prepared->original_labels.index({0, 0, 1}).item<int64_t>() == 2);
  auto open_upper = variates;
  open_upper.label_flip = torch::ones(slot_shape);
  // CLEANUP-IGNORE: Open-interval and zero-ratio label-noise cases require explicit distinct transform inputs and their own unchanged-label oracle.
  const auto open_upper_unflipped = rfdetr::transform_denoising_targets(
      prepared->original_labels, prepared->original_boxes, prepared->valid_slots,
      config.num_classes - 1, config.training_supervision.denoising, open_upper);
  REQUIRE(torch::equal(open_upper_unflipped.labels, prepared->original_labels));
  const auto distinct_labels =
      torch::tensor({{{0, 2}}}, torch::TensorOptions().dtype(torch::kInt64));
  const auto distinct_boxes =
      torch::tensor({{{{0.4F, 0.6F, 0.2F, 0.4F}, {0.7F, 0.3F, 0.1F, 0.2F}}}});
  const auto distinct_valid = torch::ones({1, 1, 2}, torch::TensorOptions().dtype(torch::kBool));
  rfdetr::DenoisingVariates distinct;
  distinct.center = torch::tensor({0.125F, 0.875F, 0.25F, 0.75F}).view({1, 1, 2, 2});
  distinct.size = torch::tensor({0.2F, 0.8F, 0.3F, 0.7F}).view({1, 1, 2, 2});
  distinct.label_flip = torch::tensor({{{0.49F, 1.0F}}});
  distinct.other_label = torch::zeros({1, 1, 2}, torch::TensorOptions().dtype(torch::kInt64));
  const auto independently_noised =
      rfdetr::transform_denoising_targets(distinct_labels, distinct_boxes, distinct_valid, 3,
                                          config.training_supervision.denoising, distinct);
  const auto expected_center_offsets =
      (distinct.center * 2.0F - 1.0F) * distinct_boxes.slice(-1, 2, 4) *
      (0.5F * config.training_supervision.denoising.center_noise_scale);
  const auto expected_extent_scales =
      1.0F - config.training_supervision.denoising.size_noise_scale +
      2.0F * config.training_supervision.denoising.size_noise_scale * distinct.size;
  REQUIRE(torch::allclose(independently_noised.center_offsets, expected_center_offsets));
  REQUIRE(torch::allclose(independently_noised.extent_scales, expected_extent_scales));
  REQUIRE(int64_values(independently_noised.labels) == std::vector<int64_t>{1, 2});
  auto one_class_config = denoising_config(1);
  one_class_config.training_supervision.denoising.label_noise_ratio = 1.0F;
  rfdetr::TrainingSupervisionImpl one_class(one_class_config, one_class_config.num_classes - 1);
  // CLEANUP-IGNORE: The one-class noise oracle and reference-convention test exercise different invariants.
  one_class.initialize(102);
  const auto one_targets =
      batched_targets({torch::tensor({{0.5F, 0.5F, 0.2F, 0.2F}})},
                      {torch::tensor({0}, torch::TensorOptions().dtype(torch::kInt64))});
  rfdetr::DenoisingVariates one_variates;
  one_variates.center = torch::full({1, 2, 1, 2}, 0.5F);
  one_variates.size = torch::full({1, 2, 1, 2}, 0.5F);
  one_variates.label_flip = torch::zeros({1, 2, 1});
  const auto one_prepared = one_class.prepare_denoising(
      one_targets, {1, 2, 3, 4}, torch::Device(torch::kCPU), torch::kFloat32, &one_variates);
  REQUIRE(one_prepared.has_value());
  REQUIRE((one_prepared->original_labels == 0).all().item<bool>());
  const auto one_transformed = rfdetr::transform_denoising_targets(
      one_prepared->original_labels, one_prepared->original_boxes, one_prepared->valid_slots, 1,
      one_class_config.training_supervision.denoising, one_variates);
  REQUIRE((one_transformed.labels == 0).all().item<bool>());
  auto zero_flip_config = config;
  zero_flip_config.training_supervision.denoising.label_noise_ratio = 0.0F;
  // CLEANUP-IGNORE: Open-interval and zero-ratio label-noise cases require explicit distinct transform inputs and their own unchanged-label oracle.
  const auto zero_ratio_unflipped = rfdetr::transform_denoising_targets(
      prepared->original_labels, prepared->original_boxes, prepared->valid_slots,
      zero_flip_config.num_classes - 1, zero_flip_config.training_supervision.denoising, variates);
  REQUIRE(torch::equal(zero_ratio_unflipped.labels, prepared->original_labels));
  const auto all_empty =
      batched_targets({torch::zeros({0, 4}), torch::zeros({0, 4})},
                      {torch::zeros({0}, torch::TensorOptions().dtype(torch::kInt64)),
                       torch::zeros({0}, torch::TensorOptions().dtype(torch::kInt64))});
  REQUIRE_FALSE(supervision.prepare_denoising(all_empty, {9, 3, 2, 7}, torch::Device(torch::kCPU),
                                              torch::kFloat32));
}

TEST_CASE("test_dn_center_underflow_other_label_bijection_and_step_determinism", kSupervisionTags) {
  auto config = denoising_config();
  config.training_supervision.denoising.center_noise_scale = rfdetr::kSupervisionOpenUnitMinimum;
  config.training_supervision.denoising.label_noise_ratio = 1.0F;
  rfdetr::TrainingSupervisionImpl supervision(config, config.num_classes - 1);
  supervision.initialize(103);
  const auto targets = batched_targets(
      {torch::tensor(
          {{0.5F, 0.5F, 0.2F, 0.3F}, {0.4F, 0.6F, 0.1F, 0.15F}, {0.7F, 0.3F, 0.25F, 0.2F}})},
      {torch::tensor({0, 1, 2}, torch::TensorOptions().dtype(torch::kInt64))});
  rfdetr::DenoisingVariates variates;
  variates.center = torch::zeros({1, 2, 3, 2});
  variates.size = torch::full({1, 2, 3, 2}, 0.5F);
  variates.label_flip = torch::zeros({1, 2, 3});
  variates.other_label =
      torch::tensor({0, 0, 1, 1, 1, 0}, torch::TensorOptions().dtype(torch::kInt64))
          .view({1, 2, 3});
  const auto prepared = supervision.prepare_denoising(
      targets, {1, 0, 0, 0}, torch::Device(torch::kCPU), torch::kFloat32, &variates);
  REQUIRE(prepared.has_value());
  const auto transformed = rfdetr::transform_denoising_targets(
      prepared->original_labels, prepared->original_boxes, prepared->valid_slots,
      config.num_classes - 1, config.training_supervision.denoising, variates);
  const auto transformed_centers = transformed.boxes.view({1, 2, 3, 4}).slice(-1, 0, 2);
  const auto source_centers =
      targets.all_boxes.view({1, 1, 3, 4}).slice(-1, 0, 2).expand({1, 2, 3, 2});
  REQUIRE(torch::equal(transformed_centers, source_centers));
  REQUIRE(int64_values(transformed.labels.index({0, 0})) == std::vector<int64_t>{1, 0, 1});
  REQUIRE(int64_values(transformed.labels.index({0, 1})) == std::vector<int64_t>{2, 2, 0});
  const auto noised_labels = supervision.named_parameters(true)["denoising_label_embedding.weight"];
  REQUIRE(noised_labels.size(0) == 3);
  auto deterministic_config = denoising_config();
  rfdetr::TrainingSupervisionImpl deterministic(deterministic_config,
                                                deterministic_config.num_classes - 1);
  deterministic.initialize(104);
  const rfdetr::TrainingStepIdentity identity{55, 8, 3, 144};
  const auto first = deterministic.prepare_denoising(targets, identity, torch::Device(torch::kCPU),
                                                     torch::kFloat32);
  const auto intervening = deterministic.prepare_denoising(
      targets, {55, 8, 3, 145}, torch::Device(torch::kCPU), torch::kFloat32);
  const auto repeated = deterministic.prepare_denoising(
      targets, identity, torch::Device(torch::kCPU), torch::kFloat32);
  REQUIRE(first.has_value());
  REQUIRE(intervening.has_value());
  REQUIRE(repeated.has_value());
  REQUIRE(torch::equal(first->content, repeated->content));
  REQUIRE(torch::equal(first->normalized_references, repeated->normalized_references));
  REQUIRE(torch::equal(first->target_indices, repeated->target_indices));
  REQUIRE_FALSE(torch::equal(first->normalized_references, intervening->normalized_references));
}

TEST_CASE("test_split_self_attention_matches_equation_seven_and_symmetric_group_layout",
          kSupervisionTags) {
  torch::manual_seed(105);
  const auto layout_with_denoising = [](rfdetr::SupervisedQueryLayout ordinary) {
    const auto options = torch::TensorOptions().dtype(torch::kBool);
    return rfdetr::DecoderQueryLayout{.ordinary = ordinary,
                                      .denoising_groups = 2,
                                      .denoising_queries_per_group = 2,
                                      .denoising_key_padding = torch::zeros({1, 2, 2}, options),
                                      .denoising_valid_slots = torch::ones({1, 2, 2}, options)};
  };
  auto attention =
      torch::nn::MultiheadAttention(torch::nn::MultiheadAttentionOptions(4, 2).dropout(0.0));
  const auto target = torch::rand({1, 6, 4}).set_requires_grad(true);
  const auto position = torch::rand({1, 6, 4});
  const auto equation_layout = layout_with_denoising({1, 2});
  const auto split =
      rfdetr::isolated_group_self_attention(attention, target, position, equation_layout);
  const auto equation_seven = dense_group_attention(attention, target, position, {2, 2, 2}, true);
  CAPTURE((split.narrow(1, 0, 2) - equation_seven.narrow(1, 0, 2)).abs().max().item<float>());
  REQUIRE(torch::allclose(split.narrow(1, 0, 2), equation_seven.narrow(1, 0, 2), 1.0e-6, 1.0e-6));
  const auto grouped_target = torch::rand({1, 10, 4}).set_requires_grad(true);
  const auto grouped_position = torch::rand({1, 10, 4});
  const auto grouped_layout = layout_with_denoising({2, 3});
  const auto grouped_split = rfdetr::isolated_group_self_attention(
      attention, grouped_target, grouped_position, grouped_layout);
  const auto symmetric =
      dense_group_attention(attention, grouped_target, grouped_position, {3, 3, 2, 2}, false);
  REQUIRE(torch::allclose(grouped_split, symmetric, 1.0e-6, 1.0e-6));
  auto mutated = grouped_target.detach().clone();
  mutated.index_put_({0, Slice(6, 8)}, mutated.index({0, Slice(6, 8)}) + 100.0F);
  const auto mutated_output =
      rfdetr::isolated_group_self_attention(attention, mutated, grouped_position, grouped_layout);
  REQUIRE(torch::allclose(grouped_split.narrow(1, 0, 6), mutated_output.narrow(1, 0, 6), 1.0e-6,
                          1.0e-6));
  REQUIRE(torch::allclose(grouped_split.narrow(1, 8, 2), mutated_output.narrow(1, 8, 2), 1.0e-6,
                          1.0e-6));
  auto ordinary_mutated = grouped_target.detach().clone();
  ordinary_mutated.index_put_({0, Slice(0, 3)}, ordinary_mutated.index({0, Slice(0, 3)}) - 100.0F);
  const auto ordinary_mutated_output = rfdetr::isolated_group_self_attention(
      attention, ordinary_mutated, grouped_position, grouped_layout);
  REQUIRE(torch::allclose(grouped_split.narrow(1, 3, 7), ordinary_mutated_output.narrow(1, 3, 7),
                          1.0e-6, 1.0e-6));
  grouped_split.narrow(1, 6, 2).sum().backward();
  REQUIRE(grouped_target.grad().narrow(1, 6, 2).abs().sum().item<float>() > 0.0F);
  REQUIRE(grouped_target.grad().narrow(1, 0, 6).abs().sum().item<float>() == 0.0F);
  REQUIRE(grouped_target.grad().narrow(1, 8, 2).abs().sum().item<float>() == 0.0F);
}

TEST_CASE("test_dn_direct_loss_auxiliary_gating_padding_and_retained_graphs", kSupervisionTags) {
  auto config = denoising_config();
  config.aux_loss = false;
  config.cls_loss_coef = 2.0;
  config.bbox_loss_coef = 5.0;
  config.giou_loss_coef = 2.0;
  rfdetr::TrainingSupervisionImpl supervision(config, config.num_classes - 1);
  supervision.initialize(106);
  const auto targets =
      batched_targets({torch::tensor({{0.5F, 0.5F, 0.2F, 0.2F}}), torch::zeros({0, 4})},
                      {torch::tensor({1}, torch::TensorOptions().dtype(torch::kInt64)),
                       torch::zeros({0}, torch::TensorOptions().dtype(torch::kInt64))});
  const auto prepared = supervision.prepare_denoising(targets, {7, 2, 1, 9},
                                                      torch::Device(torch::kCPU), torch::kFloat32);
  REQUIRE(prepared.has_value());
  auto make_outputs = [&](const rfdetr::DenoisingQueryBatch& prepared_batch, float shift) {
    rfdetr::ModelOutputs outputs;
    rfdetr::DenoisingOutputs denoising;
    denoising.groups = prepared_batch.layout.denoising_groups;
    denoising.queries_per_group = prepared_batch.layout.denoising_queries_per_group;
    denoising.original_labels = prepared_batch.original_labels;
    denoising.original_boxes = prepared_batch.original_boxes;
    denoising.valid_slots = prepared_batch.valid_slots;
    denoising.target_indices = prepared_batch.target_indices;
    const int64_t batch = prepared_batch.valid_slots.size(0);
    const int64_t groups = prepared_batch.layout.denoising_groups;
    const int64_t queries = prepared_batch.layout.denoising_queries_per_group;
    denoising.main.pred_logits =
        torch::full({batch, groups, queries, 4}, shift).set_requires_grad(true);
    denoising.main.pred_boxes =
        (prepared_batch.original_boxes + shift).clone().set_requires_grad(true);
    denoising.aux_outputs.push_back(
        {torch::full({batch, groups, queries, 4}, shift + 0.1F).set_requires_grad(true),
         (prepared_batch.original_boxes + shift + 0.1F).clone().set_requires_grad(true)});
    outputs.denoising = std::move(denoising);
    outputs.main.pred_logits = torch::zeros({batch, 4, 4}).set_requires_grad(true);
    outputs.main.pred_boxes = torch::zeros({batch, 4, 4}).set_requires_grad(true);
    outputs.main.pred_masks = torch::zeros({batch, 4, 2, 2}).set_requires_grad(true);
    rfdetr::OutputLayer encoder;
    encoder.pred_logits = torch::zeros({batch, 4, 4}).set_requires_grad(true);
    encoder.pred_boxes = torch::zeros({batch, 4, 4}).set_requires_grad(true);
    outputs.enc_outputs = std::move(encoder);
    return outputs;
  };
  // CLEANUP-IGNORE: The existing output factory and loss API are exercised with different supervision owners and expected auxiliary contributions.
  auto first_outputs = make_outputs(*prepared, 0.05F);
  const auto first = supervision.loss(first_outputs, targets, {torch::tensor(1.0F)}, true);
  REQUIRE(torch::allclose(first.total, first.classification + first.box + first.giou));
  REQUIRE(torch::equal(first.total, first.denoising));
  first.total.backward();
  REQUIRE(first_outputs.denoising->main.pred_logits.grad().defined());
  REQUIRE(first_outputs.denoising->main.pred_boxes.grad().defined());
  REQUIRE_FALSE(first_outputs.denoising->aux_outputs.front().pred_logits.grad().defined());
  REQUIRE(first_outputs.denoising->main.pred_logits.grad().index({1}).abs().sum().item<float>() ==
          0.0F);
  REQUIRE_FALSE(first_outputs.main.pred_logits.grad().defined());
  REQUIRE_FALSE(first_outputs.main.pred_masks->grad().defined());
  REQUIRE_FALSE(first_outputs.enc_outputs->pred_logits.grad().defined());
  auto auxiliary_config = config;
  auxiliary_config.aux_loss = true;
  rfdetr::TrainingSupervisionImpl auxiliary_supervision(auxiliary_config,
                                                        auxiliary_config.num_classes - 1);
  auxiliary_supervision.initialize(106);
  // CLEANUP-IGNORE: The existing output factory and loss API are exercised with different supervision owners and expected auxiliary contributions.
  auto auxiliary_outputs = make_outputs(*prepared, 0.05F);
  const auto auxiliary_loss =
      auxiliary_supervision.loss(auxiliary_outputs, targets, {torch::tensor(1.0F)}, true);
  REQUIRE(auxiliary_loss.total.item<float>() > first.total.item<float>());
  auxiliary_loss.total.backward();
  REQUIRE(auxiliary_outputs.denoising->aux_outputs.front().pred_logits.grad().defined());
  REQUIRE(auxiliary_outputs.denoising->aux_outputs.front().pred_boxes.grad().defined());
  // CLEANUP-IGNORE: Retained output creation is independent from production DN gradient retention.
  auto retained_first = make_outputs(*prepared, 0.02F);
  // CLEANUP-IGNORE: This retained graph transition has its own target topology and lifetime assertions.
  const auto retained_first_loss =
      supervision.loss(retained_first, targets, {torch::tensor(1.0F)}, true).total;
  const auto other_targets = batched_targets(
      {torch::tensor({{0.4F, 0.4F, 0.1F, 0.1F}, {0.7F, 0.7F, 0.2F, 0.2F}}), torch::zeros({0, 4})},
      {torch::tensor({0, 2}, torch::TensorOptions().dtype(torch::kInt64)),
       torch::zeros({0}, torch::TensorOptions().dtype(torch::kInt64))});
  const auto other_prepared = supervision.prepare_denoising(
      other_targets, {7, 2, 1, 10}, torch::Device(torch::kCPU), torch::kFloat32);
  REQUIRE(other_prepared.has_value());
  auto retained_second = make_outputs(*other_prepared, 0.08F);
  const auto retained_second_loss =
      supervision.loss(retained_second, other_targets, {torch::tensor(2.0F)}, true).total;
  static_cast<void>(supervision.prepare_denoising(targets, {7, 2, 1, 11},
                                                  torch::Device(torch::kCPU), torch::kFloat32));
  retained_second_loss.backward();
  retained_first_loss.backward();
  REQUIRE(retained_first.denoising->main.pred_boxes.grad().defined());
  REQUIRE(retained_second.denoising->main.pred_boxes.grad().defined());
}

TEST_CASE("test_production_dn_forward_preserves_reference_and_output_boundaries",
          kSupervisionTags) {
  const auto run_case = [](const rfdetr::TrainAssignmentKind assignment, const bool bbox_reparam,
                           const bool segmentation, const std::uint64_t seed) {
    auto config = production_denoising_config(assignment, bbox_reparam, segmentation);
    config.dec_layers = segmentation ? 4 : 2;
    torch::manual_seed(seed);
    // CLEANUP-IGNORE: Each test constructs and trains its own model with a different denoising configuration and seed; the alias is only a local name for that owner.
    rfdetr::NativeRfDetrModel model(
        config, rfdetr::testsupport::synthetic_training_layout(config.num_classes - 1));
    auto& owner = (model);
    owner.train(true);
    owner.initialize_training_supervision(seed + 1U);
    const auto boxes = torch::tensor({{0.25F, 0.75F, 0.2F, 0.4F}, {0.7F, 0.35F, 0.15F, 0.1F}});
    const auto labels = torch::tensor({0, 1}, torch::TensorOptions().dtype(torch::kInt64));
    const auto targets = batched_targets({boxes}, {labels}, config.num_queries);
    const rfdetr::TrainingStepIdentity identity{seed, 7, 2, 19};
    const auto image = torch::rand({3, 64, 64});
    auto outputs = owner.forward_with_denoising(rfdetr::nested_tensor_from_tensor_list({image}),
                                                targets, identity);
    REQUIRE(outputs.aux_outputs.empty());
    REQUIRE(outputs.main.pred_logits.size(1) == config.num_queries);
    REQUIRE(outputs.main.pred_boxes.size(1) == config.num_queries);
    REQUIRE(outputs.denoising.has_value());
    const auto& denoising = *outputs.denoising;
    REQUIRE(denoising.groups == 2);
    REQUIRE(denoising.queries_per_group == 2);
    REQUIRE(denoising.main.pred_logits.sizes().vec() ==
            std::vector<int64_t>{1, 2, 2, config.num_classes});
    REQUIRE(denoising.main.pred_boxes.sizes().vec() == std::vector<int64_t>{1, 2, 2, 4});
    REQUIRE(torch::equal(denoising.original_labels.index({0, 0}), labels));
    REQUIRE(torch::allclose(denoising.original_boxes.index({0, 0}), boxes));
    REQUIRE(int64_values(denoising.target_indices.index({0, 0})) == std::vector<int64_t>{0, 1});
    REQUIRE(int64_values(denoising.target_indices.index({0, 1})) == std::vector<int64_t>{0, 1});
    REQUIRE(outputs.main.query_features.has_value() ==
            (assignment == rfdetr::TrainAssignmentKind::MatchFree));
    if (outputs.main.query_features) {
      REQUIRE(outputs.main.query_features->size(2) == config.num_queries);
    }
    REQUIRE(outputs.enc_outputs.has_value() == segmentation);
    if (outputs.enc_outputs) {
      REQUIRE(outputs.enc_outputs->pred_logits.size(1) == config.num_queries);
    }
    REQUIRE(outputs.main.sparse_pred_masks.has_value() == segmentation);
    REQUIRE(denoising.main.sparse_pred_masks.has_value() == segmentation);
    if (segmentation) {
      REQUIRE(denoising.main.sparse_pred_masks->query_features.size(1) ==
              denoising.groups * denoising.queries_per_group);
      REQUIRE(denoising.main.sparse_pred_masks->spatial_features.is_same(
          outputs.main.sparse_pred_masks->spatial_features));
      REQUIRE(denoising.main.sparse_pred_masks->bias.is_same(outputs.main.sparse_pred_masks->bias));
    }
    if (outputs.main.sparse_pred_masks) {
      REQUIRE(outputs.main.sparse_pred_masks->query_features.size(1) == config.num_queries);
    }
    rfdetr::TrainingSupervisionImpl oracle(config, config.num_classes - 1);
    oracle.initialize(seed + 1U);
    const auto prepared =
        oracle.prepare_denoising(targets, identity, torch::Device(torch::kCPU), torch::kFloat32);
    REQUIRE(prepared.has_value());
    // The production bbox head starts with a zero final layer. Equality to
    // the normalized preparation proves that direct references reach
    // reparameterized refinement and inverse-sigmoid references reach
    // additive refinement before the common normalized output.
    REQUIRE(torch::allclose(denoising.main.pred_boxes,
                            prepared->normalized_references.view_as(denoising.main.pred_boxes),
                            1.0e-6, 1.0e-6));
    const auto changed_identity = rfdetr::TrainingStepIdentity{seed, 7, 2, 20};
    const auto changed = owner.forward_with_denoising(
        rfdetr::nested_tensor_from_tensor_list({image.clone()}), targets, changed_identity);
    REQUIRE(torch::allclose(outputs.main.pred_logits, changed.main.pred_logits, 1.0e-6, 1.0e-6));
    REQUIRE(torch::allclose(outputs.main.pred_boxes, changed.main.pred_boxes, 1.0e-6, 1.0e-6));
    REQUIRE_FALSE(
        torch::equal(outputs.denoising->main.pred_boxes, changed.denoising->main.pred_boxes));
    if (segmentation) {
      REQUIRE(torch::allclose(outputs.main.sparse_pred_masks->query_features,
                              changed.main.sparse_pred_masks->query_features, 1e-6, 1e-6));
      REQUIRE(torch::equal(outputs.main.sparse_pred_masks->spatial_features,
                           changed.main.sparse_pred_masks->spatial_features));
      REQUIRE_FALSE(torch::equal(denoising.main.sparse_pred_masks->query_features,
                                 changed.denoising->main.sparse_pred_masks->query_features));
    }
    owner.eval();
    torch::NoGradGuard no_grad;
    const auto inference =
        owner.forward(rfdetr::nested_tensor_from_tensor_list({image.clone()}), segmentation);
    REQUIRE(inference.aux_outputs.empty());
    REQUIRE_FALSE(inference.denoising.has_value());
    REQUIRE(inference.main.pred_logits.size(1) == config.num_queries);
    if (segmentation && assignment == rfdetr::TrainAssignmentKind::MatchFree) {
      auto deployment_config = config;
      deployment_config.training_supervision = {};
      rfdetr::NativeRfDetrModel deployment(
          deployment_config,
          rfdetr::testsupport::synthetic_training_layout(config.num_classes - 1));
      std::vector<rfdetr::NormalizedModelStateEntry> state;
      for (const auto& parameter : owner.named_parameters(true))
        if (!parameter.key().starts_with("training_supervision."))
          state.push_back({parameter.key(), parameter.value()});
      for (const auto& buffer : owner.named_buffers(true))
        if (!buffer.key().starts_with("training_supervision."))
          state.push_back({buffer.key(), buffer.value()});
      static_cast<void>(deployment.load_normalized_state(state, true));
      deployment.eval();
      for (const auto& parameter : deployment.named_parameters(true))
        REQUIRE_FALSE(parameter.key().starts_with("training_supervision."));
      const auto deployed =
          deployment.forward(rfdetr::nested_tensor_from_tensor_list({image.clone()}), true);
      require_layer_equal(inference.main, deployed.main);
      REQUIRE(inference.main.pred_masks.has_value());
      REQUIRE_FALSE(inference.main.sparse_pred_masks.has_value());
      const auto captured =
          owner.forward_for_match_free(rfdetr::nested_tensor_from_tensor_list({image.clone()}));
      REQUIRE(captured.main.sparse_pred_masks.has_value());
      REQUIRE_FALSE(captured.main.pred_masks.has_value());
      const auto& sparse = *captured.main.sparse_pred_masks;
      REQUIRE(torch::allclose(
          *inference.main.pred_masks,
          torch::einsum("bchw,bqc->bqhw", {sparse.spatial_features, sparse.query_features}) +
              sparse.bias,
          1e-6, 1e-6));
    }
    rfdetr::OutputTensors postprocess_input;
    postprocess_input.pred_logits = inference.main.pred_logits;
    postprocess_input.pred_boxes = inference.main.pred_boxes;
    const auto postprocessed =
        rfdetr::postprocess_output_batch_fixed_size(postprocess_input, 64, 64, config.num_select);
    REQUIRE(postprocessed.size() == 1);
    REQUIRE(postprocessed.boxes.size(1) == config.num_select);
    REQUIRE(postprocessed.counts[0].item<int64_t>() == config.num_select);
  };
  run_case(rfdetr::TrainAssignmentKind::Hungarian, true, true, 112);
  run_case(rfdetr::TrainAssignmentKind::MatchFree, false, false, 113);
  run_case(rfdetr::TrainAssignmentKind::MatchFree, true, true, 114);
}

TEST_CASE("test_production_dn_retained_graph_scratch_padding_and_gradients", kSupervisionTags) {
  auto config = production_denoising_config(rfdetr::TrainAssignmentKind::MatchFree, true);
  config.aux_loss = true;
  config.dec_layers = 2;
  torch::manual_seed(114);
  // CLEANUP-IGNORE: Each test constructs and trains its own model with a different denoising configuration and seed; the alias is only a local name for that owner.
  rfdetr::NativeRfDetrModel model(
      config, rfdetr::testsupport::synthetic_training_layout(config.num_classes - 1));
  auto& owner = (model);
  owner.train(true);
  owner.initialize_training_supervision(0x5a5aULL);
  const auto image = torch::rand({3, 64, 64});
  const auto first_targets = batched_targets(
      {torch::tensor({{0.4F, 0.6F, 0.2F, 0.25F}})},
      {torch::tensor({0}, torch::TensorOptions().dtype(torch::kInt64))}, config.num_queries);
  auto first = owner.forward_with_denoising(rfdetr::nested_tensor_from_tensor_list({image}),
                                            first_targets, {71, 3, 1, 4});
  REQUIRE(first.denoising.has_value());
  first.denoising->main.pred_logits.retain_grad();
  first.denoising->main.pred_boxes.retain_grad();
  REQUIRE(first.denoising->aux_outputs.size() == 1);
  first.denoising->aux_outputs.front().pred_logits.retain_grad();
  first.denoising->aux_outputs.front().pred_boxes.retain_grad();
  const auto first_loss =
      owner.supervision_loss(first, first_targets, {torch::tensor(1.0F)}, true).total;
  const auto second_targets = batched_targets(
      {torch::tensor({{0.2F, 0.3F, 0.1F, 0.15F}, {0.75F, 0.7F, 0.2F, 0.2F}}), torch::zeros({0, 4})},
      {torch::tensor({1, 2}, torch::TensorOptions().dtype(torch::kInt64)),
       torch::zeros({0}, torch::TensorOptions().dtype(torch::kInt64))},
      config.num_queries);
  auto second = owner.forward_with_denoising(
      rfdetr::nested_tensor_from_tensor_list({image.clone(), image.clone()}), second_targets,
      {71, 3, 1, 5});
  REQUIRE(second.denoising.has_value());
  REQUIRE(second.denoising->queries_per_group == 2);
  REQUIRE_FALSE(second.denoising->valid_slots.index({1}).any().item<bool>());
  REQUIRE((second.denoising->target_indices.index({1}) == -1).all().item<bool>());
  REQUIRE(torch::isfinite(second.denoising->main.pred_logits.index({1})).all().item<bool>());
  REQUIRE(torch::isfinite(second.denoising->main.pred_boxes.index({1})).all().item<bool>());
  second.denoising->main.pred_logits.retain_grad();
  second.denoising->main.pred_boxes.retain_grad();
  const auto second_loss =
      owner.supervision_loss(second, second_targets, {torch::tensor(2.0F)}, true).total;
  const auto high_water_targets = batched_targets(
      {torch::tensor(
          {{0.2F, 0.2F, 0.1F, 0.1F}, {0.5F, 0.5F, 0.2F, 0.2F}, {0.8F, 0.8F, 0.1F, 0.1F}})},
      {torch::tensor({0, 1, 2}, torch::TensorOptions().dtype(torch::kInt64))}, config.num_queries);
  static_cast<void>(owner.forward_with_denoising(
      rfdetr::nested_tensor_from_tensor_list({image.clone()}), high_water_targets, {71, 3, 1, 6}));
  second_loss.backward();
  first_loss.backward();
  require_finite_gradients({first.denoising->main.pred_logits, first.denoising->main.pred_boxes,
                            first.denoising->aux_outputs.front().pred_logits,
                            first.denoising->aux_outputs.front().pred_boxes,
                            second.denoising->main.pred_logits, second.denoising->main.pred_boxes});
  REQUIRE(second.denoising->main.pred_logits.grad().index({1}).abs().sum().item<float>() == 0.0F);
  REQUIRE(second.denoising->main.pred_boxes.grad().index({1}).abs().sum().item<float>() == 0.0F);
  for (const auto& name :
       {"training_supervision.denoising_label_embedding.weight",
        "training_supervision.denoising_task_embedding.weight",
        "training_supervision.ground_truth_mlp.linear1.weight", "class_embed.weight",
        "bbox_embed.layers.2.weight", "transformer.decoder.layers.0.self_attn.in_proj_weight"}) {
    const auto parameters = owner.named_parameters(true);
    const auto* parameter = parameters.find(name);
    REQUIRE(parameter != nullptr);
    tensor_fixture::require_finite_gradient(*parameter);
    REQUIRE(parameter->grad().abs().sum().item<float>() > 0.0F);
  }
  for (auto& parameter : owner.parameters(true)) {
    parameter.mutable_grad() = torch::Tensor();
  }
  const auto empty_targets = batched_targets(
      {torch::zeros({0, 4})}, {torch::zeros({0}, torch::TensorOptions().dtype(torch::kInt64))},
      config.num_queries);
  const auto empty = owner.forward_with_denoising(
      rfdetr::nested_tensor_from_tensor_list({image.clone()}), empty_targets, {71, 3, 1, 7});
  REQUIRE_FALSE(empty.denoising.has_value());
  const auto ordinary_empty =
      owner.forward_for_match_free(rfdetr::nested_tensor_from_tensor_list({image.clone()}));
  require_layer_equal(empty.main, ordinary_empty.main);
  REQUIRE(torch::equal(*empty.main.query_features, *ordinary_empty.main.query_features));
  REQUIRE(empty.aux_outputs.size() == ordinary_empty.aux_outputs.size());
  for (std::size_t index = 0; index < empty.aux_outputs.size(); ++index) {
    require_layer_equal(empty.aux_outputs[index], ordinary_empty.aux_outputs[index]);
    REQUIRE(torch::equal(*empty.aux_outputs[index].query_features,
                         *ordinary_empty.aux_outputs[index].query_features));
  }
  const auto empty_loss = owner.supervision_loss(empty, empty_targets, {torch::tensor(0.0F)}, true);
  REQUIRE(empty_loss.total.item<float>() > 0.0F);
  empty_loss.total.backward();
  const auto parameters = owner.named_parameters(true);
  for (const auto& name : {"training_supervision.denoising_label_embedding.weight",
                           "training_supervision.denoising_task_embedding.weight"}) {
    const auto* parameter = parameters.find(name);
    REQUIRE(parameter != nullptr);
    REQUIRE(parameter->grad().defined());
    REQUIRE(parameter->grad().abs().sum().item<float>() == 0.0F);
  }
  const auto over_capacity_targets = batched_targets(
      {torch::full({config.num_queries + 1, 4}, 0.2F)},
      {torch::zeros({config.num_queries + 1}, torch::TensorOptions().dtype(torch::kInt64))},
      config.num_queries);
  const auto over_capacity =
      owner.forward_with_denoising(rfdetr::nested_tensor_from_tensor_list({image.clone()}),
                                   over_capacity_targets, {71, 3, 1, 8});
  REQUIRE(over_capacity.main.pred_logits.size(1) == config.num_queries);
  REQUIRE(over_capacity.denoising.has_value());
  REQUIRE(over_capacity.denoising->queries_per_group == config.num_queries + 1);
  const auto over_capacity_loss =
      owner.supervision_loss(over_capacity, over_capacity_targets,
                             {torch::tensor(static_cast<float>(config.num_queries + 1))}, true);
  REQUIRE(torch::isfinite(over_capacity_loss.total).item<bool>());
  over_capacity_loss.total.backward();
  REQUIRE_FALSE(rfdetr::training_supervision_query_layout_valid(
      config.training_supervision, std::numeric_limits<std::size_t>::max(), 2U, 0U));
  REQUIRE_FALSE(rfdetr::training_supervision_query_layout_valid(
      config.training_supervision, 0U, 1U, std::numeric_limits<std::size_t>::max()));
  REQUIRE_FALSE(rfdetr::training_supervision_query_layout_valid(
      config.training_supervision, std::numeric_limits<std::size_t>::max() - 1U, 1U, 1U));
}

TEST_CASE("test_dn_reference_conventions_inference_removal_and_disabled_exact_path",
          kSupervisionTags) {
  auto dn_config = denoising_config();
  rfdetr::TrainingSupervisionImpl supervision(dn_config, dn_config.num_classes - 1);
  supervision.initialize(108);
  const auto targets =
      batched_targets({torch::tensor({{0.25F, 0.75F, 0.2F, 0.4F}})},
                      {torch::tensor({1}, torch::TensorOptions().dtype(torch::kInt64))});
  rfdetr::DenoisingVariates variates;
  variates.center = torch::full({1, 2, 1, 2}, 0.5F);
  variates.size = torch::full({1, 2, 1, 2}, 0.5F);
  variates.label_flip = torch::full({1, 2, 1}, 1.0F);
  variates.other_label = torch::zeros({1, 2, 1}, torch::TensorOptions().dtype(torch::kInt64));
  const auto prepared = supervision.prepare_denoising(
      targets, {2, 4, 6, 8}, torch::Device(torch::kCPU), torch::kFloat32, &variates);
  REQUIRE(prepared.has_value());
  const auto reparameterized_reference = prepared->normalized_references;
  const auto additive_reference = rfdetr::inverse_sigmoid(prepared->normalized_references);
  REQUIRE(torch::allclose(additive_reference.sigmoid(), reparameterized_reference, 1.0e-6, 1.0e-6));
  const auto zero_delta = torch::zeros_like(reparameterized_reference);
  const auto reparameterized_result =
      rfdetr::testsupport::reference_reparam_boxes(reparameterized_reference, zero_delta);
  REQUIRE(torch::equal(reparameterized_result, reparameterized_reference));
  auto inactive_config = production_detection_config();
  inactive_config.aux_loss = false;
  inactive_config.two_stage = false;
  inactive_config.group_detr = 1;
  auto active_config = inactive_config;
  active_config.training_supervision.denoising.enabled = true;
  torch::manual_seed(109);
  rfdetr::NativeRfDetrModel inactive(
      inactive_config,
      rfdetr::testsupport::synthetic_training_layout(inactive_config.num_classes - 1));
  torch::manual_seed(109);
  rfdetr::NativeRfDetrModel active(
      active_config, rfdetr::testsupport::synthetic_training_layout(active_config.num_classes - 1));
  auto& inactive_owner = (inactive);
  auto& active_owner = (active);
  inactive_owner.eval();
  active_owner.eval();
  const auto image = torch::zeros({3, 64, 64});
  torch::NoGradGuard no_grad;
  // CLEANUP-IGNORE: Separate denoising configurations independently compare their forward results with the existing layer oracle; the matched prefix omits distinct output-contract assertions.
  const auto inactive_output =
      inactive_owner.forward(rfdetr::nested_tensor_from_tensor_list({image}), false);
  const auto active_output =
      active_owner.forward(rfdetr::nested_tensor_from_tensor_list({image.clone()}), false);
  require_layer_equal(inactive_output.main, active_output.main);
  REQUIRE_FALSE(inactive_output.denoising.has_value());
  REQUIRE_FALSE(active_output.denoising.has_value());
  for (const auto& parameter : inactive_owner.named_parameters(true)) {
    REQUIRE_FALSE(parameter.key().starts_with("training_supervision."));
  }
  const auto active_parameters = active_owner.named_parameters(true);
  REQUIRE(active_parameters.find("training_supervision.denoising_label_embedding.weight") !=
          nullptr);
  REQUIRE(active_parameters.find("training_supervision.denoising_task_embedding.weight") !=
          nullptr);
  REQUIRE(active_parameters.find("training_supervision.ground_truth_mlp.linear1.weight") ==
          nullptr);
}

TEST_CASE("test_dn_all_empty_loss_is_finite_and_parameter_anchored", kSupervisionTags) {
  auto config = denoising_config();
  rfdetr::TrainingSupervisionImpl supervision(config, config.num_classes - 1);
  supervision.initialize(110);
  rfdetr::ModelOutputs outputs;
  outputs.main.pred_logits = torch::zeros({2, 4, 4}).set_requires_grad(true);
  // CLEANUP-IGNORE: All-empty prediction tensors prove DN parameter anchoring, not nonempty loss setup.
  outputs.main.pred_boxes = torch::zeros({2, 4, 4}).set_requires_grad(true);
  const auto targets =
      batched_targets({torch::zeros({0, 4}), torch::zeros({0, 4})},
                      {torch::zeros({0}, torch::TensorOptions().dtype(torch::kInt64)),
                       // CLEANUP-IGNORE: Two empty rows specifically exercise the zero-target path.
                       torch::zeros({0}, torch::TensorOptions().dtype(torch::kInt64))});
  // CLEANUP-IGNORE: Different empty-target contracts explicitly require finite loss before opposite zero and positive-value expectations.
  const auto loss = supervision.loss(outputs, targets, {torch::tensor(0.0F)}, true);
  REQUIRE(torch::isfinite(loss.total).item<bool>());
  REQUIRE(loss.total.item<float>() == 0.0F);
  loss.total.backward();
  for (const auto& parameter : supervision.named_parameters(true)) {
    REQUIRE(parameter.value().grad().defined());
    REQUIRE(parameter.value().grad().abs().sum().item<float>() == 0.0F);
  }
}

TEST_CASE("test_active_empty_loss_anchors_every_selected_mask_operand", kSupervisionTags) {
  const auto run_case = [](const bool auxiliary_and_encoder) {
    auto config = denoising_config();
    config.task = rfdetr::ModelTask::Segmentation;
    config.aux_loss = auxiliary_and_encoder;
    config.two_stage = auxiliary_and_encoder;
    config.dec_layers = auxiliary_and_encoder ? 2 : 1;
    rfdetr::TrainingSupervisionImpl supervision(config, config.num_classes - 1);
    supervision.initialize(112);
    const auto make_layer = [](const bool dense) {
      rfdetr::OutputLayer layer;
      layer.pred_logits = torch::zeros({1, 4, 4}).set_requires_grad(true);
      layer.pred_boxes = torch::zeros({1, 4, 4}).set_requires_grad(true);
      if (dense) {
        layer.pred_masks = torch::zeros({1, 4, 2, 2}).set_requires_grad(true);
      } else {
        layer.sparse_pred_masks =
            rfdetr::SparsePredMasks{torch::zeros({1, 8, 2, 2}).set_requires_grad(true),
                                    torch::zeros({1, 4, 8}).set_requires_grad(true),
                                    torch::zeros({1, 4, 1}).set_requires_grad(true)};
      }
      return layer;
    };
    rfdetr::ModelOutputs outputs;
    outputs.main = make_layer(false);
    if (auxiliary_and_encoder) {
      outputs.aux_outputs.push_back(make_layer(true));
      outputs.enc_outputs = make_layer(false);
    }
    // CLEANUP-IGNORE: Distinct empty-target supervision paths independently construct their expected batch and exercise their own loss owner.
    const auto targets = batched_targets(
        {torch::zeros({0, 4})}, {torch::zeros({0}, torch::TensorOptions().dtype(torch::kInt64))});
    const auto loss = supervision.loss(outputs, targets, {torch::tensor(0.0F)}, true);
    REQUIRE(loss.total.item<float>() == 0.0F);
    loss.total.backward();
    const auto require_zero_gradient = [](const torch::Tensor& tensor) {
      REQUIRE(tensor.grad().defined());
      REQUIRE(tensor.grad().abs().sum().item<float>() == 0.0F);
    };
    outputs.for_each_layer([&](rfdetr::CriterionLayer, const rfdetr::OutputLayer& layer) {
      if (layer.pred_masks) {
        require_zero_gradient(*layer.pred_masks);
      }
      if (layer.sparse_pred_masks) {
        require_zero_gradient(layer.sparse_pred_masks->spatial_features);
        require_zero_gradient(layer.sparse_pred_masks->query_features);
        require_zero_gradient(layer.sparse_pred_masks->bias);
      }
    });
  };
  run_case(false);
  run_case(true);
}

TEST_CASE("test_dn_preparation_and_objective_remain_fp32_under_cuda_autocast", kSupervisionTags) {
  MMLTK_SKIP_IF_NO_CUDA("CUDA device unavailable; GPU coverage remains unverified");
  auto config = denoising_config();
  rfdetr::TrainingSupervisionImpl supervision(config, config.num_classes - 1);
  supervision.initialize(111);
  // CLEANUP-OFF: This CUDA-autocast fixture proves DN dtype boundaries, not timing-lease setup.
  supervision.to(torch::Device(torch::kCUDA));
  const auto float_options = torch::TensorOptions().dtype(torch::kFloat32).device(torch::kCUDA);
  const auto integer_options = torch::TensorOptions().dtype(torch::kInt64).device(torch::kCUDA);
  const auto targets = batched_targets({torch::tensor({{0.5F, 0.5F, 0.2F, 0.2F}}, float_options)},
                                       {torch::tensor({1}, integer_options)});
  // CLEANUP-ON
  std::optional<mmltk::backend::ml::cuda::TorchAutocastScope> autocast;
  autocast.emplace(true, torch::kFloat16);
  const auto prepared = supervision.prepare_denoising(targets, {4, 3, 2, 1},
                                                      targets.all_boxes.device(), torch::kFloat16);
  REQUIRE(prepared.has_value());
  REQUIRE(prepared->content.scalar_type() == torch::kFloat16);
  REQUIRE(prepared->normalized_references.scalar_type() == torch::kFloat32);
  rfdetr::ModelOutputs outputs;
  rfdetr::DenoisingOutputs denoising;
  denoising.groups = prepared->layout.denoising_groups;
  denoising.queries_per_group = prepared->layout.denoising_queries_per_group;
  denoising.original_labels = prepared->original_labels;
  denoising.original_boxes = prepared->original_boxes;
  denoising.valid_slots = prepared->valid_slots;
  denoising.target_indices = prepared->target_indices;
  denoising.main.pred_logits =
      torch::zeros({1, 2, 1, 4}, torch::TensorOptions().dtype(torch::kFloat16).device(torch::kCUDA))
          .set_requires_grad(true);
  denoising.main.pred_boxes =
      prepared->original_boxes.to(torch::kFloat16).clone().set_requires_grad(true);
  outputs.denoising = std::move(denoising);
  outputs.main.pred_logits =
      torch::zeros({1, 4, 4}, torch::TensorOptions().dtype(torch::kFloat16).device(torch::kCUDA))
          .set_requires_grad(true);
  outputs.main.pred_boxes =
      torch::zeros({1, 4, 4}, torch::TensorOptions().dtype(torch::kFloat16).device(torch::kCUDA))
          .set_requires_grad(true);
  const auto loss = supervision.loss(outputs, targets, {torch::tensor(1.0F, float_options)}, true);
  require_float32({loss.total, loss.classification, loss.box, loss.giou});
  autocast.reset();
  loss.total.backward();
  require_finite_gradients(
      {outputs.denoising->main.pred_logits, outputs.denoising->main.pred_boxes});
}

TEST_CASE("test_feature_initialization_is_reproducible_and_independent_of_dn_toggle",
          kSupervisionTags) {
  auto match_only_config = match_free_config();
  auto combined_config = match_only_config;
  combined_config.training_supervision.denoising.enabled = true;
  auto dn_only_config = combined_config;
  dn_only_config.training_supervision.assignment = rfdetr::TrainAssignmentKind::Hungarian;
  rfdetr::TrainingSupervisionImpl match_only(match_only_config, match_only_config.num_classes - 1);
  rfdetr::TrainingSupervisionImpl combined(combined_config, combined_config.num_classes - 1);
  rfdetr::TrainingSupervisionImpl dn_only(dn_only_config, dn_only_config.num_classes - 1);
  const auto rng_before = at::detail::getDefaultCPUGenerator().get_state().clone();
  match_only.initialize(0x12345678ULL);
  combined.initialize(0x12345678ULL);
  dn_only.initialize(0x12345678ULL);
  REQUIRE(torch::equal(rng_before, at::detail::getDefaultCPUGenerator().get_state()));
  const auto match_parameters = match_only.named_parameters(true);
  const auto combined_parameters = combined.named_parameters(true);
  for (const auto& parameter : match_parameters) {
    // CLEANUP-IGNORE: Named buffers and isolated supervision parameters are independent equality oracles with distinct inventories.
    const auto* other = combined_parameters.find(parameter.key());
    REQUIRE(other != nullptr);
    REQUIRE(torch::equal(parameter.value(), *other));
  }
  REQUIRE(combined_parameters.find("denoising_label_embedding.weight") != nullptr);
  REQUIRE(combined_parameters.find("denoising_task_embedding.weight") != nullptr);
  const auto dn_parameters = dn_only.named_parameters(true);
  REQUIRE(torch::equal(combined_parameters["denoising_label_embedding.weight"],
                       dn_parameters["denoising_label_embedding.weight"]));
  REQUIRE(torch::equal(combined_parameters["denoising_task_embedding.weight"],
                       dn_parameters["denoising_task_embedding.weight"]));
  REQUIRE_THROWS(match_only.initialize(0x12345678ULL));
}
}  // namespace

TEST_CASE("Pairwise mask contractions match independent dense values and gradients",
          "[rfdetr][training_supervision][parity]") {
  const auto targets = torch::tensor({{{1.F, 0.F, 1.F}, {0.F, 1.F, 0.F}, {0.F, 0.F, 0.F}},
                                      {{0.F, 1.F, 1.F}, {1.F, 0.F, 0.F}, {1.F, 1.F, 1.F}}});
  auto logits =
      (torch::arange(12, torch::kFloat32).view({2, 2, 3}) * 0.2F - 1.F).set_requires_grad(true);
  auto reference = independent_leaf(logits);
  const auto expanded = reference.unsqueeze(2), labels = targets.unsqueeze(1);
  const auto ce =
      (torch::softplus(-expanded) * labels + torch::softplus(expanded) * (1 - labels)).mean(-1);
  const auto probability = expanded.sigmoid();
  const auto dice =
      1 - (2 * (probability * labels).sum(-1) + 1) / (probability.sum(-1) + labels.sum(-1) + 1);
  const auto actual_ce = rfdetr::batch_sigmoid_ce_loss(logits, targets, false);
  const auto actual_dice = rfdetr::batch_dice_loss(logits, targets, false);
  REQUIRE(torch::allclose(actual_ce, ce, 1e-6, 1e-6));
  REQUIRE(torch::allclose(actual_dice, dice, 1e-6, 1e-6));
  const auto weights = torch::arange(12, torch::kFloat32).reshape({2, 2, 3}) * 0.07F + 0.1F;
  ((actual_ce * 1.7F + actual_dice * 2.3F) * weights).sum().backward();
  ((ce * 1.7F + dice * 2.3F) * weights).sum().backward();
  REQUIRE(torch::allclose(logits.grad(), reference.grad(), 1e-5, 1e-6));
}

TEST_CASE("Sampled mask content distinguishes probes and retains projection gradients",
          "[rfdetr][training_supervision][parity]") {
  auto config = match_free_config(rfdetr::ModelTask::Segmentation);
  config.mask_point_sample_ratio = 1;
  rfdetr::TrainingSupervisionImpl owner(config, 2);
  owner.initialize(812);
  install_oracle_projections(owner);
  set_parameter(owner, "mask_projection.weight", torch::tensor({{0.7F, -0.2F}, {0.1F, 0.9F}}));
  const auto query = torch::tensor({{{{1.F, 0.2F}, {0.2F, 1.F}, {0.6F, 0.4F}}}});
  auto layer = oracle_layer(query);
  auto spatial = torch::tensor({{{{1.F, 3.F}}, {{4.F, 2.F}}}}).set_requires_grad(true);
  auto mask_query = query.squeeze(1).clone().set_requires_grad(true);
  auto bias = torch::zeros({1}).set_requires_grad(true);
  layer.sparse_pred_masks = rfdetr::SparsePredMasks{spatial, mask_query, bias};
  auto targets = one_image_targets(
      torch::tensor(
          {{0.5F, 0.5F, 0.2F, 0.25F}, {0.5F, 0.5F, 0.2F, 0.25F}, {0.5F, 0.5F, 0.2F, 0.25F}}),
      torch::ones({3}, torch::kInt64));
  targets.packed_masks = rfdetr::PackedTargetMasks{
    torch::tensor({{int64_t{1}}, {int64_t{2}}, {int64_t{0}}}, torch::kInt64), 1, 2};
  const auto indices = torch::arange(3, torch::kInt64).view({1, 3});
  const auto valid = torch::ones({1, 3}, torch::kBool);
  const auto coords = torch::tensor({{{0.25F, 0.5F}, {0.75F, 0.5F}}});
  const auto samples = rfdetr::sample_pairwise_masks(layer, targets, indices, valid, 1, coords);
  REQUIRE(torch::equal(samples.spatial, spatial.flatten(2)));
  auto dense_spatial = independent_leaf(spatial);
  auto dense_query = independent_leaf(mask_query);
  auto dense_bias = independent_leaf(bias);
  const auto dense_logits =
      (torch::einsum("bchw,bqc->bqhw", {dense_spatial, dense_query}) + dense_bias).flatten(2);
  REQUIRE(torch::allclose(samples.logits, dense_logits));
  const auto sampled_gradients =
      torch::autograd::grad({samples.logits.square().sum()}, {spatial, mask_query, bias}, {}, true);
  const auto dense_gradients = torch::autograd::grad({dense_logits.square().sum()},
                                                     {dense_spatial, dense_query, dense_bias});
  for (std::size_t index = 0; index < sampled_gradients.size(); ++index)
    REQUIRE(torch::allclose(sampled_gradients[index], dense_gradients[index], 1e-6, 1e-6));
  REQUIRE(torch::equal(samples.targets, torch::tensor({{{1.F, 0.F}, {0.F, 1.F}, {0.F, 0.F}}})));
  const auto labels = targets.all_labels.unsqueeze(0), boxes = targets.all_boxes.unsqueeze(0);
  auto wrong_width = samples;
  wrong_width.spatial = torch::ones({1, 3, 2});
  REQUIRE_THROWS(owner.correspondence(labels, boxes, valid, query, &wrong_width));
  const auto actual = owner.correspondence(labels, boxes, valid, query, &samples);
  REQUIRE_FALSE(torch::allclose(actual.dense.index({0, 0, 0}), actual.dense.index({0, 0, 1})));
  REQUIRE(torch::isfinite(actual.dense).all().item<bool>());
  auto expected_spatial = independent_leaf(spatial);
  auto expected_weight = torch::tensor({{0.7F, -0.2F}, {0.1F, 0.9F}}).set_requires_grad(true);
  // Independently select the two foreground pixels; empty support pools to zero.
  const auto pooled = torch::stack({expected_spatial.index({0, Slice(), 0, 0}),
                                    expected_spatial.index({0, Slice(), 0, 1}), torch::zeros({2})},
                                   0)
                          .unsqueeze(0);
  const auto encoded = torch::cat({torch::one_hot(labels, 2).to(torch::kFloat32), boxes}, -1);
  const auto first =
      torch::relu(torch::linear(encoded,
                                torch::tensor({{1.F, -0.5F, 0.2F, 0.3F, -0.1F, 0.4F},
                                               {-0.25F, 0.75F, -0.3F, 0.1F, 0.5F, 0.2F}}),
                                torch::tensor({0.1F, 0.2F})));
  const auto base = torch::linear(first, torch::tensor({{0.8F, -0.2F}, {0.3F, 0.7F}}),
                                  torch::tensor({0.05F, -0.1F}));
  const auto probes = base + torch::linear(pooled, expected_weight);
  const auto expected =
      torch::softmax(torch::matmul(probes, query.squeeze(1).transpose(1, 2)) / std::sqrt(2.F), -1)
          .unsqueeze(1);
  REQUIRE(torch::allclose(actual.dense, expected, 1e-6, 1e-6));
  const auto weights = torch::arange(9, torch::kFloat32).view({1, 1, 3, 3}).square();
  (actual.dense * weights).sum().backward();
  (expected * weights).sum().backward();
  auto parameters = owner.named_parameters();
  auto* projection = parameters.find("mask_projection.weight");
  REQUIRE(projection);
  REQUIRE(torch::allclose(projection->grad(), expected_weight.grad(), 1e-5, 1e-5));
  REQUIRE(torch::allclose(spatial.grad(), expected_spatial.grad(), 1e-5, 1e-5));
  REQUIRE(projection->grad().abs().sum().item<float>() > 0.F);
  {
    torch::NoGradGuard no_grad;
    projection->sub_(projection->grad() * 0.01F);
    expected_weight.sub_(expected_weight.grad() * 0.01F);
    REQUIRE(torch::allclose(*projection, expected_weight, 1e-6, 1e-6));
  }
  const auto permutation = torch::tensor({2, 0, 1}, torch::kInt64);
  auto permuted = samples;
  permuted.targets = samples.targets.index_select(1, permutation);
  const auto reordered =
      owner.correspondence(labels.index_select(1, permutation), boxes.index_select(1, permutation),
                           valid, query, &permuted);
  const auto original = owner.correspondence(labels, boxes, valid, query, &samples);
  REQUIRE(torch::allclose(reordered.dense, original.dense.index_select(2, permutation)));
  REQUIRE(torch::allclose(reordered.sparse_normalized,
                          original.sparse_normalized.index_select(2, permutation)));
  auto missing = targets;
  missing.packed_masks.reset();
  REQUIRE_THROWS(rfdetr::sample_pairwise_masks(layer, missing, indices, valid, 1, coords));
  REQUIRE_THROWS(rfdetr::sample_pairwise_masks(layer, targets, indices, valid, 0, coords));
  const auto minimum = rfdetr::sample_pairwise_masks(layer, targets, indices, valid, 1000);
  REQUIRE(minimum.logits.size(-1) == 1);
  auto padded = valid.clone();
  padded.index_put_({0, 2}, false);
  const auto padded_samples =
      rfdetr::sample_pairwise_masks(layer, targets, indices, padded, 1, coords);
  REQUIRE(padded_samples.targets[0][2].sum().item<float>() == 0.F);
}

TEST_CASE("Mask supervision groups layers and disabled terms preserve the box objective",
          "[rfdetr][training_supervision][parity]") {
  const auto topology = mmltk::common::system::NumaTopology::Capture();
  rfdetr::MatcherWorkspace matcher(topology.permitted_nodes.front(), true);
  matcher.enable_statistics();
  rfdetr::ScopedRuntimeContext scope(nullptr, 0, &matcher);
  // A one-pixel field fixes every sampled value independently of coordinates.
  // Distinct layer contents still require distinct conditioned probe graphs.
  for (const int groups : {1, 2})
    for (const bool sum_groups : {false, true})
      for (const int mode : {0, 1, 2, 3, 4}) {
        auto config = match_free_config();
        config.task = (mode != 0) ? rfdetr::ModelTask::Segmentation : rfdetr::ModelTask::Detection;
        config.group_detr = groups;
        config.sum_group_losses = sum_groups;
        config.aux_loss = true;
        config.two_stage = true;
        config.dec_layers = 2;
        config.mask_point_sample_ratio = 1;
        config.mask_ce_loss_coef = mode == 2 || mode == 4 ? 1.7 : 0.0;
        config.mask_dice_loss_coef = mode == 3 || mode == 4 ? 2.3 : 0.0;
        const bool masks_enabled = mode >= 2;
        rfdetr::TrainingSupervisionImpl owner(config, 2);
        owner.initialize(817);
        install_oracle_projections(owner);
        if (config.has_masks())
          set_parameter(owner, "mask_projection.weight",
                        torch::tensor({{0.7F, -0.2F}, {0.1F, 0.9F}}));
        set_parameter(owner, "query_projection.weight",
                      torch::tensor({{0.8F, 0.3F}, {-0.2F, 1.1F}}));
        auto parameters = owner.named_parameters();
        torch::OrderedDict<std::string, torch::Tensor> reference_parameters;
        for (const auto& parameter : parameters)
          reference_parameters.insert(parameter.key(), independent_leaf(parameter.value()));
        auto make_layer = [&](float content) {
          auto features = oracle_features().repeat({1, groups, 1, 1}).set_requires_grad(true);
          auto layer = oracle_layer(features);
          layer.pred_logits =
              layer.pred_logits.detach().repeat({1, groups, 1}).set_requires_grad(true);
          layer.pred_boxes =
              layer.pred_boxes.detach().repeat({1, groups, 1}).set_requires_grad(true);
          layer.query_layout = rfdetr::SupervisedQueryLayout{groups, 3};
          if (config.has_masks())
            layer.sparse_pred_masks = rfdetr::SparsePredMasks{
              torch::tensor({content, 0.4F - content}).view({1, 2, 1, 1}).set_requires_grad(true),
              features.detach()
                  .squeeze(1)
                  .reshape({1, groups * 3, 2})
                  .clone()
                  .set_requires_grad(true),
              torch::zeros({1}).set_requires_grad(true)};
          return layer;
        };
        rfdetr::ModelOutputs outputs;
        outputs.main = make_layer(0.3F);
        outputs.aux_outputs = {make_layer(0.8F)};
        outputs.enc_outputs = make_layer(-0.2F);
        auto targets =
            one_image_targets(torch::full({4, 4}, 0.25F), torch::zeros({4}, torch::kInt64));
        if (masks_enabled)
          targets.packed_masks = rfdetr::PackedTargetMasks{
            torch::tensor({{int64_t{1}}, {int64_t{1}}, {int64_t{1}}, {int64_t{0}}}, torch::kInt64),
            1, 1};
        const auto rng = at::detail::getDefaultCPUGenerator().get_state();
        const auto loss = owner.loss(outputs, targets, {torch::tensor(4.F)}, true);
        const auto after = at::detail::getDefaultCPUGenerator().get_state();
        auto generator = at::detail::getDefaultCPUGenerator();
        generator.set_state(rng);
        if (masks_enabled)
          for (int layer = 0; layer < 3; ++layer)
            static_cast<void>(torch::rand({1, 1, 2}));
        REQUIRE(torch::equal(after, generator.get_state()));
        // Retain a second invocation before either backward: base encoding must be
        // local to each invocation, including all parameter and layer dependencies.
        const auto second = owner.loss(outputs, targets, {torch::tensor(4.F)}, true);
        std::vector<std::pair<torch::Tensor, torch::Tensor>> operands;
        const auto clone = [&](const torch::Tensor& tensor) {
          auto copy = independent_leaf(tensor);
          operands.emplace_back(tensor, copy);
          return copy;
        };
        const auto linear = [&](const torch::Tensor& input, const std::string& name, bool bias) {
          auto value = torch::matmul(input, reference_parameters[name + ".weight"].transpose(0, 1));
          return bias ? value + reference_parameters[name + ".bias"] : value;
        };
        const auto base =
            linear(torch::relu(
                       linear(torch::cat({torch::one_hot(targets.all_labels, 2).to(torch::kFloat32),
                                          targets.all_boxes},
                                         -1),
                              "ground_truth_mlp.linear1", true)),
                   "ground_truth_mlp.linear2", true);
        auto expected = torch::zeros({});
        auto expected_ce = torch::zeros({});
        auto expected_dice = torch::zeros({});
        auto expected_class = torch::zeros({});
        auto expected_box = torch::zeros({});
        auto expected_giou = torch::zeros({});
        auto expected_correspondence = torch::zeros({});
        const double divisor = 4.0 * (sum_groups ? 1 : groups);
        for (const auto* layer : rfdetr::testsupport::three_output_layers(outputs)) {
          const auto features = clone(*layer->query_features), logits = clone(layer->pred_logits),
                     boxes = clone(layer->pred_boxes);
          auto probe = base;
          torch::Tensor mask_logits;
          if (config.has_masks()) {
            const auto spatial = clone(layer->sparse_pred_masks->spatial_features);
            const auto query = clone(layer->sparse_pred_masks->query_features);
            const auto bias = clone(layer->sparse_pred_masks->bias);
            // Preserve explicit zero edges even when the layer does not sample masks.
            expected = expected + (spatial.sum() + query.sum() + bias.sum()) * 0.0F;
            if (masks_enabled) {
              const auto support = torch::tensor({{1.F}, {1.F}, {1.F}, {0.F}});
              probe = probe + linear(support * spatial.reshape({1, 2}), "mask_projection", false);
              mask_logits = (query * spatial.reshape({1, 1, 2})).sum(-1) + bias;
            }
          }
          probe = linear(probe, "query_projection", false);
          const auto keys = linear(linear(torch::relu(linear(features, "query_mlp.linear1", true)),
                                          "query_mlp.linear2", true),
                                   "key_projection", false);
          const auto dense =
              torch::softmax(torch::matmul(probe, keys.transpose(-1, -2)) / std::sqrt(2.0), -1);
          const auto assignment = dense.detach();
          const auto winner_mask = torch::one_hot(assignment.argmax(-1), 3).to(torch::kBool);
          const auto column_max = std::get<0>(
              torch::where(winner_mask, assignment, torch::zeros_like(assignment)).max(-2, true));
          const auto selected =
              (column_max > 0) &
              (assignment >= config.training_supervision.match_free.rho * column_max);
          const auto retained = torch::where(selected, dense, torch::zeros_like(dense));
          const auto sparse = retained / (retained.sum(-1, true) + 1.0e-8F);
          const auto objective = [&](const torch::Tensor& cost) {
            return (config.training_supervision.match_free.correspondence_weight *
                        (dense * cost).sum() +
                    config.training_supervision.match_free.query_weight * (sparse * cost).sum()) /
                   divisor;
          };
          const auto grouped_logits = logits.reshape({1, groups, 3, 3});
          const auto probability = grouped_logits.sigmoid();
          const auto negative =
              (1 - config.focal_alpha) * probability.square() * torch::softplus(grouped_logits);
          const auto positive = config.focal_alpha * (1 - probability.select(-1, 0)).square() *
                                torch::softplus(-grouped_logits.select(-1, 0));
          const auto classification =
              config.set_cost_class * (negative.sum(-1) + positive - negative.select(-1, 0))
                                          .unsqueeze(-2)
                                          .expand({1, groups, 4, 3});
          const auto grouped_boxes = boxes.reshape({1, groups, 3, 4});
          const auto box =
              config.set_cost_bbox *
              (grouped_boxes - 0.25F).abs().sum(-1).unsqueeze(-2).expand({1, groups, 4, 3});
          const auto lo = grouped_boxes.slice(-1, 0, 2) - grouped_boxes.slice(-1, 2, 4) * 0.5F;
          const auto hi = grouped_boxes.slice(-1, 0, 2) + grouped_boxes.slice(-1, 2, 4) * 0.5F;
          const auto intersection = (torch::minimum(hi, torch::full_like(hi, 0.375F)) -
                                     torch::maximum(lo, torch::full_like(lo, 0.125F)))
                                        .clamp_min(0)
                                        .prod(-1);
          const auto union_area = grouped_boxes.slice(-1, 2, 4).prod(-1) + 0.0625F - intersection;
          const auto enclosing = (torch::maximum(hi, torch::full_like(hi, 0.375F)) -
                                  torch::minimum(lo, torch::full_like(lo, 0.125F)))
                                     .prod(-1);
          const auto giou = config.set_cost_giou *
                            (1 - intersection / union_area + (enclosing - union_area) / enclosing)
                                .unsqueeze(-2)
                                .expand({1, groups, 4, 3});
          auto cost = classification + box + giou;
          auto ce = torch::zeros({}), dice = torch::zeros({});
          if (masks_enabled) {
            const auto predicted = mask_logits.reshape({1, groups, 1, 3});
            const auto truth = torch::tensor({1.F, 1.F, 1.F, 0.F}).reshape({1, 1, 4, 1});
            if (config.mask_ce_loss_coef != 0) {
              const auto pair =
                  config.mask_ce_loss_coef *
                  (truth * torch::softplus(-predicted) + (1 - truth) * torch::softplus(predicted));
              ce = objective(pair);
              cost = cost + pair;
            }
            if (config.mask_dice_loss_coef != 0) {
              const auto pair =
                  config.mask_dice_loss_coef *
                  (1 - (2 * predicted.sigmoid() * truth + 1) / (predicted.sigmoid() + truth + 1));
              dice = objective(pair);
              cost = cost + pair;
            }
          }
          const auto cls = objective(classification), l1 = objective(box),
                     generalized = objective(giou);
          expected_class = expected_class + cls;
          expected_box = expected_box + l1;
          expected_giou = expected_giou + generalized;
          expected_correspondence = expected_correspondence +
                                    config.training_supervision.match_free.correspondence_weight *
                                        (dense * cost).sum() / divisor;
          expected = expected + cls + l1 + generalized + ce + dice;
          expected_ce = expected_ce + ce;
          expected_dice = expected_dice + dice;
          if (layer == &outputs.main) {
            REQUIRE(torch::allclose(loss.main.classification, cls, 1e-5, 1e-6));
            if (config.has_masks()) {
              REQUIRE(torch::allclose(loss.main.mask_ce, ce, 1e-5, 1e-6));
              REQUIRE(torch::allclose(loss.main.mask_dice, dice, 1e-5, 1e-6));
            }
          }
        }
        for (const auto& parameter : reference_parameters)
          expected = expected + parameter.value().sum() * 0.0F;
        REQUIRE(torch::allclose(loss.total, expected, 1e-5, 1e-6));
        REQUIRE(torch::allclose(loss.classification, expected_class, 1e-5, 1e-6));
        REQUIRE(torch::allclose(loss.box, expected_box, 1e-5, 1e-6));
        REQUIRE(torch::allclose(loss.giou, expected_giou, 1e-5, 1e-6));
        REQUIRE(torch::allclose(loss.correspondence, expected_correspondence, 1e-5, 1e-6));
        REQUIRE(torch::allclose(loss.mask_ce, expected_ce, 1e-5, 1e-6));
        REQUIRE(torch::allclose(loss.mask_dice, expected_dice, 1e-5, 1e-6));
        REQUIRE(torch::allclose(
            loss.total,
            loss.main.classification + loss.main.box + loss.main.giou + loss.auxiliary +
                (config.has_masks() ? loss.main.mask_ce + loss.main.mask_dice : torch::zeros({})),
            1e-5, 1e-6));
        loss.total.backward();
        second.total.backward();
        (expected * 2).backward();
        for (const auto& [actual, reference] : operands) {
          REQUIRE(actual.grad().defined());
          REQUIRE(reference.grad().defined());
          REQUIRE(torch::allclose(actual.grad(), reference.grad(), 2e-4, 2e-5));
        }
        for (const auto& parameter : parameters) {
          auto reference = reference_parameters[parameter.key()];
          REQUIRE(parameter.value().grad().defined());
          REQUIRE(reference.grad().defined());
          REQUIRE(torch::allclose(parameter.value().grad(), reference.grad(), 2e-4, 2e-5));
          torch::NoGradGuard no_grad;
          parameter.value().sub_(parameter.value().grad() * 0.01F);
          reference.sub_(reference.grad() * 0.01F);
          REQUIRE(torch::allclose(parameter.value(), reference, 1e-5, 1e-6));
        }
        REQUIRE(matcher.statistics().cost_submissions == 0);
        REQUIRE(matcher.statistics().materializations == 0);
      }
}

TEST_CASE("Inactive mask scalars retain full correspondence nonfinite and gradient edges",
          "[rfdetr][training_supervision]") {
  for (const bool nonfinite : {false, true}) {
    auto config = match_free_config(rfdetr::ModelTask::Segmentation);
    config.mask_ce_loss_coef = 0;
    config.mask_dice_loss_coef = 0;
    rfdetr::TrainingSupervisionImpl owner(config, 2);
    owner.initialize(817);
    install_oracle_projections(owner);
    auto features = torch::ones({2, 1, 3, 2});
    if (nonfinite)
      features.index_put_({1, 0, 2, 1}, std::numeric_limits<float>::quiet_NaN());
    features.set_requires_grad(true);
    auto outputs = oracle_outputs(features);
    outputs.main.pred_logits =
        outputs.main.pred_logits.detach().repeat({2, 1, 1}).set_requires_grad(true);
    outputs.main.pred_boxes =
        outputs.main.pred_boxes.detach().repeat({2, 1, 1}).set_requires_grad(true);
    const auto targets =
        batched_targets({torch::full({1, 4}, 0.25F), torch::full({1, 4}, 0.25F)},
                        {torch::zeros({1}, torch::kInt64), torch::zeros({1}, torch::kInt64)});
    const auto loss = owner.loss(outputs, targets, {torch::tensor(2.F)}, true);
    require_mask_nan(loss, nonfinite);
    if (!nonfinite) {
      (loss.mask_ce + loss.mask_dice).backward();
      REQUIRE(features.grad().defined());
      REQUIRE(features.grad().abs().sum().item<float>() == 0.F);
      for (const auto& parameter : owner.named_parameters())
        if (parameter.key() != "mask_projection.weight") {
          REQUIRE(parameter.value().grad().defined());
          REQUIRE(parameter.value().grad().abs().sum().item<float>() == 0.F);
        }
    }
  }
}

TEST_CASE(
    "Foreground-free focal classification uses one explicit group divisor and analytic gradient",
    "[rfdetr][training_supervision][parity]") {
  for (const int groups : {1, 2})
    for (const bool sum_groups : {false, true}) {
      auto config = match_free_config(rfdetr::ModelTask::Segmentation);
      config.group_detr = groups;
      config.sum_group_losses = sum_groups;
      config.aux_loss = true;
      config.two_stage = true;
      config.dec_layers = 2;
      rfdetr::TrainingSupervisionImpl owner(config, 2);
      owner.initialize(914);
      auto make_layer = [&] {
        auto layer = oracle_layer(torch::ones({2, groups, 3, 2}).set_requires_grad(true));
        layer.pred_logits =
            layer.pred_logits.detach().repeat({2, groups, 1}).set_requires_grad(true);
        layer.pred_boxes = layer.pred_boxes.detach().repeat({2, groups, 1}).set_requires_grad(true);
        layer.query_layout = rfdetr::SupervisedQueryLayout{groups, 3};
        layer.sparse_pred_masks =
            rfdetr::SparsePredMasks{torch::ones({2, 2, 1, 1}).set_requires_grad(true),
                                    torch::ones({2, groups * 3, 2}).set_requires_grad(true),
                                    torch::zeros({1}).set_requires_grad(true)};
        return layer;
      };
      rfdetr::ModelOutputs outputs;
      outputs.main = make_layer();
      outputs.aux_outputs = {make_layer()};
      outputs.enc_outputs = make_layer();
      const auto targets =
          batched_targets({torch::empty({0, 4}), torch::empty({0, 4})},
                          {torch::empty({0}, torch::kInt64), torch::empty({0}, torch::kInt64)});
      // CLEANUP-IGNORE: This oracle checks RNG around its own foreground-free input; the other case checks a distinct DN mask input through the same loss API.
      const auto rng = at::detail::getDefaultCPUGenerator().get_state();
      const auto loss = owner.loss(outputs, targets, {torch::tensor(0.F)}, true);
      REQUIRE(torch::equal(rng, at::detail::getDefaultCPUGenerator().get_state()));
      const auto probability = outputs.main.pred_logits.detach().sigmoid();
      const double scale =
          config.set_cost_class * (1 - config.focal_alpha) / (sum_groups ? 1 : groups);
      const auto expected = -scale * (probability.square() * torch::log1p(-probability)).sum();
      REQUIRE(torch::allclose(loss.total, expected * 3, 1e-6, 1e-6));
      REQUIRE(torch::allclose(loss.main.classification, expected, 1e-6, 1e-6));
      REQUIRE(loss.main.mask_ce.item<float>() == 0.F);
      REQUIRE(loss.main.mask_dice.item<float>() == 0.F);
      loss.total.backward();
      const auto derivative =
          scale * (probability.pow(3) -
                   2 * probability.square() * (1 - probability) * torch::log1p(-probability));
      for (const auto* layer : rfdetr::testsupport::three_output_layers(outputs)) {
        REQUIRE(torch::allclose(layer->pred_logits.grad(), derivative, 1e-6, 1e-6));
        REQUIRE(layer->pred_boxes.grad().abs().sum().item<float>() == 0.F);
        REQUIRE(layer->sparse_pred_masks->spatial_features.grad().abs().sum().item<float>() == 0.F);
      }
      for (const auto& parameter : owner.named_parameters()) {
        REQUIRE(parameter.value().grad().defined());
        REQUIRE(parameter.value().grad().abs().sum().item<float>() == 0.F);
      }
    }
}

TEST_CASE("Direct mask sampling preserves explicit operands and default or private draw streams",
          "[rfdetr][training_supervision]") {
  std::vector<torch::Device> devices{torch::Device(torch::kCPU)};
  if (mmltk::testsupport::checked_cuda_device_count() > 0)
    devices.emplace_back(torch::kCUDA, 0);
  for (const auto& device : devices) {
    const auto options = torch::TensorOptions().device(device).dtype(torch::kFloat32);
    const auto masks = torch::arange(30, options).reshape({2, 3, 5}) * 0.17 - 2.1;
    rfdetr::PreparedTargets targets;
    targets.batch_size = 2;
    targets.packed_masks = rfdetr::PackedTargetMasks{
      torch::tensor({{int64_t{0x5555}}, {int64_t{0x3333}}}, options.dtype(torch::kInt64)), 3, 5};
    const auto indices = torch::arange(2, options.dtype(torch::kInt64));
    auto global = device.is_cuda() ? at::cuda::detail::getDefaultCUDAGenerator(device.index())
                                   : at::detail::getDefaultCPUGenerator();
    const auto initial = global.get_state();
    const rfdetr::DirectMaskRandomSeeds seeds{281, 947};
    auto private_generator = device.is_cuda()
                                 ? at::cuda::detail::createCUDAGenerator(device.index())
                                 : at::detail::createCPUGenerator();
    private_generator.set_current_seed(seeds.candidates);
    const auto candidates = at::rand({2, 15, 2}, private_generator, options);
    private_generator.set_current_seed(seeds.remainder);
    const auto remainder = at::rand({2, 2, 2}, private_generator, options);
    for (const bool seeded : {false, true})
      for (const int injection : {0, 1, 2, 3}) {
        global.set_state(initial);
        rfdetr::LayerMaskSamples supplied;
        if (injection & 1)
          supplied.uncertain_candidates = 1.0 - candidates;
        if (injection & 2)
          supplied.uncertain_random = 1.0 - remainder;
        auto expected_samples = supplied;
        if (!expected_samples.uncertain_candidates.defined())
          expected_samples.uncertain_candidates =
              seeded ? candidates : torch::rand({2, 15, 2}, options);
        if (!expected_samples.uncertain_random.defined())
          expected_samples.uncertain_random = seeded ? remainder : torch::rand({2, 2, 2}, options);
        const auto expected_state = global.get_state();
        const auto expected =
            rfdetr::sample_direct_masks(masks, targets, indices, 3, expected_samples);
        global.set_state(initial);
        const auto actual = rfdetr::sample_direct_masks(
            masks, targets, indices, 3, supplied, seeded ? std::optional{seeds} : std::nullopt);
        REQUIRE(torch::equal(actual.logits, expected.logits));
        REQUIRE(torch::equal(actual.targets, expected.targets));
        REQUIRE(torch::equal(global.get_state(), expected_state));
      }
    for (const bool candidate : {false, true})
      for (const int invalid_kind : {0, 1, 2}) {
        if (invalid_kind == 2 && device.is_cpu())
          continue;
        rfdetr::LayerMaskSamples invalid{{}, candidates, remainder};
        auto& operand = candidate ? invalid.uncertain_candidates : invalid.uncertain_random;
        if (invalid_kind == 0)
          operand = operand.narrow(1, 0, 1);
        if (invalid_kind == 1)
          operand = operand.to(torch::kFloat64);
        if (invalid_kind == 2)
          operand = operand.cpu();
        REQUIRE_THROWS_AS(rfdetr::sample_direct_masks(masks, targets, indices, 3, invalid, seeds),
                          std::invalid_argument);
      }
    global.set_state(initial);
  }
}

TEST_CASE("DN private mask sampling replays owned outputs without changing ordinary draws",
          "[rfdetr][training_supervision]") {
  auto config = mask_denoising_config();
  config.mask_ce_loss_coef = 1.3;
  config.mask_dice_loss_coef = 2.1;
  config.mask_point_sample_ratio = 2;
  rfdetr::TrainingSupervisionImpl owner(config, config.num_classes - 1);
  owner.initialize(701);
  auto targets =
      batched_targets({torch::full({2, 4}, 0.3F), torch::full({1, 4}, 0.4F)},
                      {torch::tensor({0, 1}, torch::kInt64), torch::tensor({2}, torch::kInt64)});
  targets.packed_masks = rfdetr::PackedTargetMasks{
    torch::tensor({{int64_t{0x3333}}, {int64_t{0xcccc}}, {int64_t{0}}}, torch::kInt64), 4, 4};
  const rfdetr::TrainingStepIdentity identity{701, 4, 0, 9};
  const auto make_outputs = [&](rfdetr::TrainingSupervisionImpl& supervision,
                                rfdetr::TrainingStepIdentity step) {
    const auto prepared =
        supervision.prepare_denoising(targets, step, torch::Device(torch::kCPU), torch::kFloat32);
    REQUIRE(prepared);
    rfdetr::ModelOutputs result;
    auto dn = rfdetr::testsupport::denoising_output_fixture(*prepared);
    const auto make_layer = [] {
      rfdetr::DenoisingOutputLayer layer;
      layer.pred_logits = torch::full({2, 2, 2, 4}, 0.1F).set_requires_grad(true);
      layer.pred_boxes = torch::full({2, 2, 2, 4}, 0.2F).set_requires_grad(true);
      layer.sparse_pred_masks = rfdetr::SparsePredMasks{
        (torch::arange(64, torch::kFloat32).reshape({2, 2, 4, 4}) * 0.073 - 1.1)
            .set_requires_grad(true),
        (torch::arange(16, torch::kFloat32).reshape({2, 4, 2}) * 0.13 - 0.7)
            .set_requires_grad(true),
        torch::full({1}, 0.31F).set_requires_grad(true)};
      return layer;
    };
    dn.main = make_layer();
    dn.aux_outputs.push_back(make_layer());
    result.denoising = std::move(dn);
    return result;
  };
  // Independently spell the retained output/layer/draw schedule, then generate
  // both operands explicitly. This oracle never asks the production sampler
  // for coordinates or uses the supervision owner's seed helper.
  const auto tag_seed = [](std::uint64_t value, std::uint64_t tag) {
    value ^= tag + 0x9e3779b97f4a7c15ULL + (value << 6U) + (value >> 2U);
    // CLEANUP-IGNORE: This explicit test seed derivation is independent of the production sampling helper and must continue to detect changes to it.
    value = (value ^ (value >> 30U)) * 0xbf58476d1ce4e5b9ULL;
    value = (value ^ (value >> 27U)) * 0x94d049bb133111ebULL;
    return value ^ (value >> 31U);
  };
  const auto explicit_samples = [&](const rfdetr::ModelOutputs& output) {
    std::array<rfdetr::LayerMaskSamples, 2> samples;
    for (size_t layer = 0; layer < samples.size(); ++layer) {
      const auto seed =
          tag_seed(tag_seed(output.denoising->mask_sampling_seed, 0x4c41594552ULL), layer);
      auto candidates = at::detail::createCPUGenerator(tag_seed(seed, 0x43414e4449444154ULL));
      auto remainder = at::detail::createCPUGenerator(tag_seed(seed, 0x52414e444f4dULL));
      samples[layer].uncertain_candidates = at::rand({6, 24, 2}, candidates, torch::kFloat32);
      samples[layer].uncertain_random = at::rand({6, 2, 2}, remainder, torch::kFloat32);
    }
    return samples;
  };
  const auto before = at::detail::getDefaultCPUGenerator().get_state();
  auto first = make_outputs(owner, identity);
  const auto fixed_samples = explicit_samples(first);
  auto fixed_output = make_outputs(owner, identity);
  const auto fixed_loss =
      owner.loss(fixed_output, targets, {torch::tensor(3.F)}, true, fixed_samples);
  fixed_loss.total.backward();
  for (const int injection : {0, 1, 2, 3}) {
    auto supplied = fixed_samples;
    for (auto& sample : supplied) {
      if (!(injection & 1))
        sample.uncertain_candidates = torch::Tensor{};
      if (!(injection & 2))
        sample.uncertain_random = torch::Tensor{};
    }
    auto output = make_outputs(owner, identity);
    const auto actual = owner.loss(output, targets, {torch::tensor(3.F)}, true, supplied);
    REQUIRE(torch::equal(actual.total, fixed_loss.total));
    actual.total.backward();
    for (const auto index : {0, 1}) {
      const auto& actual_masks =
          *(index == 0 ? output.denoising->main : output.denoising->aux_outputs.front())
               .sparse_pred_masks;
      const auto& expected_masks =
          *(index == 0 ? fixed_output.denoising->main : fixed_output.denoising->aux_outputs.front())
               .sparse_pred_masks;
      REQUIRE(torch::equal(actual_masks.spatial_features.grad(),
                           expected_masks.spatial_features.grad()));
      REQUIRE(
          torch::equal(actual_masks.query_features.grad(), expected_masks.query_features.grad()));
      REQUIRE(torch::equal(actual_masks.bias.grad(), expected_masks.bias.grad()));
    }
  }
  for (const bool candidates : {false, true})
    for (const bool wrong_dtype : {false, true}) {
      auto invalid = fixed_samples;
      auto& operand = candidates ? invalid[0].uncertain_candidates : invalid[0].uncertain_random;
      operand = wrong_dtype ? operand.to(torch::kFloat64) : operand.narrow(0, 0, 1);
      REQUIRE_THROWS_AS(owner.loss(first, targets, {torch::tensor(3.F)}, true, invalid),
                        std::invalid_argument);
    }
  REQUIRE(torch::equal(before, at::detail::getDefaultCPUGenerator().get_state()));
  const auto draw = [&](rfdetr::TrainingSupervisionImpl& supervision,
                        rfdetr::TrainingStepIdentity step) {
    auto output = make_outputs(supervision, step);
    auto loss = supervision.loss(output, targets, {torch::tensor(3.F)}, true);
    return std::pair{std::move(output), std::move(loss)};
  };
  const auto original = owner.loss(first, targets, {torch::tensor(3.F)}, true);
  auto next_identity = identity;
  ++next_identity.batch_sequence;
  auto [next, next_loss] = draw(owner, next_identity);
  const auto repeated = owner.loss(first, targets, {torch::tensor(3.F)}, true);
  REQUIRE(torch::equal(original.total, repeated.total));
  const std::array<rfdetr::LayerMaskSamples, 2> unspecified;
  REQUIRE(torch::equal(original.total,
                       owner.loss(first, targets, {torch::tensor(3.F)}, true, unspecified).total));
  REQUIRE_FALSE(torch::equal(original.mask_ce, next_loss.mask_ce));
  REQUIRE(torch::equal(before, at::detail::getDefaultCPUGenerator().get_state()));
  const auto ordinary_after = rfdetr::mask_coordinates({}, 2, 11, torch::Device(torch::kCPU));
  auto generator = at::detail::getDefaultCPUGenerator();
  generator.set_state(before);
  const auto ordinary_without = rfdetr::mask_coordinates({}, 2, 11, torch::Device(torch::kCPU));
  REQUIRE(torch::equal(ordinary_after, ordinary_without));
  rfdetr::TrainingSupervisionImpl restarted(config, config.num_classes - 1);
  restarted.initialize(701);
  auto [replay, replay_loss] = draw(restarted, identity);
  REQUIRE(torch::equal(original.total, replay_loss.total));
  auto lane_identity = identity;
  lane_identity.rank = 1;
  auto [lane, lane_loss] = draw(restarted, lane_identity);
  REQUIRE(torch::equal(
      lane_loss.total,
      restarted.loss(lane, targets, {torch::tensor(3.F)}, true, explicit_samples(lane)).total));
  auto epoch_identity = identity;
  ++epoch_identity.epoch;
  auto [epoch, epoch_loss] = draw(owner, epoch_identity);
  REQUIRE_FALSE(torch::equal(original.mask_ce, epoch_loss.mask_ce));
  REQUIRE(torch::equal(
      epoch_loss.total,
      owner.loss(epoch, targets, {torch::tensor(3.F)}, true, explicit_samples(epoch)).total));
  // Physical placement does not change this logical draw's stochastic inputs.
  REQUIRE(torch::equal(original.mask_ce, lane_loss.mask_ce));
  // Reverse outstanding-loss order after another preparation, as accumulation
  // scratch can be reused or a later admitted step cancelled before backward.
  static_cast<void>(make_outputs(owner, {701, 5, 0, 100}));
  next_loss.total.backward();
  original.total.backward();
  replay_loss.total.backward();
  REQUIRE(torch::equal(first.denoising->main.sparse_pred_masks->query_features.grad(),
                       replay.denoising->main.sparse_pred_masks->query_features.grad()));
  for (const auto* output : {&first, &next}) {
    const auto& sparse = *output->denoising->main.sparse_pred_masks;
    require_finite_gradients({sparse.spatial_features, sparse.query_features, sparse.bias});
    REQUIRE(sparse.query_features.grad()[1]
                .index_select(0, torch::tensor({1, 3}, torch::kInt64))
                .count_nonzero()
                .item<int64_t>() == 0);
  }
  auto masked = make_outputs(owner, identity);
  masked.denoising->valid_slots = masked.denoising->valid_slots.clone();
  masked.denoising->valid_slots[0][0][0] = false;
  masked.denoising->target_indices = masked.denoising->target_indices.clone();
  masked.denoising->target_indices[0][0][0] = -1;
  owner.loss(masked, targets, {torch::tensor(3.F)}, true).total.backward();
  REQUIRE(masked.denoising->main.sparse_pred_masks->query_features.grad()[0][0]
              .count_nonzero()
              .item<int64_t>() == 0);
  auto empty_extent = make_outputs(owner, identity);
  empty_extent.denoising->main.sparse_pred_masks->spatial_features =
      torch::empty({2, 2, 0, 4}).set_requires_grad(true);
  owner.loss(empty_extent, targets, {torch::tensor(3.F)}, true).total.backward();
  const auto& empty_masks = *empty_extent.denoising->main.sparse_pred_masks;
  REQUIRE(empty_masks.spatial_features.grad().defined());
  REQUIRE(empty_masks.query_features.grad().count_nonzero().item<int64_t>() == 0);
  REQUIRE(empty_masks.bias.grad().item<float>() == 0.0F);
  for (const bool nonfinite : {false, true}) {
    auto empty = make_outputs(owner, identity);
    empty.denoising->valid_slots = torch::zeros_like(empty.denoising->valid_slots);
    auto empty_targets = targets;
    empty_targets.counts = {0, 0};
    empty_targets.offsets = {0, 0};
    empty_targets.target_counts = torch::zeros({2}, torch::kInt64);
    empty_targets.target_offsets = torch::zeros({2}, torch::kInt64);
    empty_targets.all_labels = torch::empty({0}, torch::kInt64);
    empty_targets.all_boxes = torch::empty({0, 4});
    empty_targets.packed_masks =
        rfdetr::PackedTargetMasks{torch::empty({0, 1}, torch::kInt64), 4, 4};
    auto& sparse = *empty.denoising->main.sparse_pred_masks;
    if (nonfinite) {
      torch::NoGradGuard no_grad;
      sparse.spatial_features[1][1][3][3] = std::numeric_limits<float>::quiet_NaN();
    }
    const auto state = at::detail::getDefaultCPUGenerator().get_state();
    const auto loss = owner.loss(empty, empty_targets, {torch::tensor(0.F)}, true);
    REQUIRE(torch::equal(state, at::detail::getDefaultCPUGenerator().get_state()));
    require_mask_nan(loss, nonfinite);
    if (!nonfinite) {
      loss.total.backward();
      tensor_fixture::require_zero_gradients(
          {sparse.spatial_features, sparse.query_features, sparse.bias});
    }
  }
}

TEST_CASE("Disabled DN masks admit missing target masks in direct and combined objectives",
          "[rfdetr][training_supervision]") {
  for (const auto assignment :
       {rfdetr::TrainAssignmentKind::Hungarian, rfdetr::TrainAssignmentKind::MatchFree}) {
    auto config = mask_denoising_config();
    config.training_supervision.assignment = assignment;
    config.mask_ce_loss_coef = 0;
    config.mask_dice_loss_coef = 0;
    rfdetr::TrainingSupervisionImpl owner(config, config.num_classes - 1);
    owner.initialize(912);
    const auto targets =
        one_image_targets(torch::full({1, 4}, 0.3F), torch::zeros({1}, torch::kInt64));
    const auto prepared = owner.prepare_denoising(targets, {912, 0, 0, 0},
                                                  torch::Device(torch::kCPU), torch::kFloat32);
    REQUIRE(prepared);
    const auto masks = [](int64_t queries) {
      return rfdetr::SparsePredMasks{torch::ones({1, 2, 2, 2}).set_requires_grad(true),
                                     torch::ones({1, queries, 2}).set_requires_grad(true),
                                     torch::zeros({1}).set_requires_grad(true)};
    };
    rfdetr::ModelOutputs outputs;
    outputs.main.pred_logits = torch::zeros({1, 4, 4}).set_requires_grad(true);
    outputs.main.pred_boxes = torch::full({1, 4, 4}, 0.2F).set_requires_grad(true);
    outputs.main.query_features = torch::ones({1, 1, 4, 4}).set_requires_grad(true);
    outputs.main.query_layout = rfdetr::SupervisedQueryLayout{1, 4};
    outputs.main.sparse_pred_masks = masks(4);
    outputs.aux_outputs = {outputs.main};
    rfdetr::DenoisingOutputs dn;
    dn.original_labels = prepared->original_labels;
    dn.original_boxes = prepared->original_boxes;
    dn.valid_slots = prepared->valid_slots;
    dn.groups = prepared->layout.denoising_groups;
    dn.queries_per_group = prepared->layout.denoising_queries_per_group;
    // No packed target masks or mask indices are needed for this objective.
    dn.main.pred_logits = torch::zeros({1, dn.groups, 1, 4}).set_requires_grad(true);
    dn.main.pred_boxes = torch::full({1, dn.groups, 1, 4}, 0.2F).set_requires_grad(true);
    dn.main.sparse_pred_masks = masks(dn.groups);
    dn.aux_outputs = {dn.main};
    outputs.denoising = std::move(dn);
    const auto random = at::detail::getDefaultCPUGenerator().get_state();
    const auto loss = owner.loss(outputs, targets, {torch::tensor(1.F)}, true);
    REQUIRE(torch::equal(random, at::detail::getDefaultCPUGenerator().get_state()));
    REQUIRE(torch::allclose(loss.total, loss.classification + loss.box + loss.giou, 1e-6, 1e-6));
    REQUIRE(loss.mask_ce.item<float>() == 0.0F);
    REQUIRE(loss.mask_dice.item<float>() == 0.0F);
    loss.total.backward();
    std::vector<rfdetr::SparsePredMasks> selected{
      *outputs.denoising->main.sparse_pred_masks,
      *outputs.denoising->aux_outputs.front().sparse_pred_masks};
    if (assignment == rfdetr::TrainAssignmentKind::MatchFree)
      selected.push_back(*outputs.main.sparse_pred_masks);
    for (const auto& mask : selected)
      tensor_fixture::require_zero_gradients(
          {mask.spatial_features, mask.query_features, mask.bias});
    outputs.denoising->main.sparse_pred_masks->query_features = torch::ones({1, 1, 2});
    REQUIRE_THROWS(owner.loss(outputs, targets, {torch::tensor(1.F)}, true));
  }
}

TEST_CASE("Selective mask helpers preserve dynamic samples values and gradients",
          "[rfdetr][training_supervision][compilation][cuda]") {
  MMLTK_SKIP_IF_NO_CUDA("CUDA unavailable; selective mask coverage unexecuted");
  rfdetr::testsupport::MatcherExecutionFixture fixture;
  rfdetr::ScopedRuntimeContext runtime(nullptr, 0, &fixture.workspace);
  for (const auto dtype : {torch::kFloat32, torch::kFloat16, torch::kBFloat16}) {
    if (dtype == torch::kBFloat16 && at::cuda::getCurrentDeviceProperties()->major < 8)
      continue;
    mmltk::backend::ml::cuda::TorchAutocastScope scope(dtype != torch::kFloat32, dtype);
    const auto options = torch::TensorOptions().device(torch::kCUDA).dtype(torch::kFloat32);
    std::array<const void*, 4> recorded{};
    for (const auto shape : {std::array<int64_t, 3>{2, 3, 7}, {4, 1, 11}, {1, 5, 3}}) {
      CAPTURE(dtype, shape);
      const auto [queries, targets, points] = shape;
      auto logits = torch::linspace(-2, 2, 2 * queries * points, options)
                        .view({2, queries, points})
                        .set_requires_grad(true);
      auto eager_logits = independent_leaf(logits);
      auto labels =
          (torch::arange(2 * targets * points, options).view({2, targets, points}).remainder(3) ==
           0)
              .to(torch::kFloat32);
      const auto pair = [&](const torch::Tensor& input, bool traced) {
        return 1.7 * rfdetr::batch_sigmoid_ce_loss(input, labels, traced) +
               2.3 * rfdetr::batch_dice_loss(input, labels, traced);
      };
      const auto actual = pair(logits, true), expected = pair(eager_logits, false);
      REQUIRE(torch::allclose(actual, expected, 2e-3, 2e-3));
      tensor_fixture::backward_squared({actual, expected});
      REQUIRE(torch::allclose(logits.grad(), eager_logits.grad(), 3e-3, 3e-3));
      auto direct = logits.detach().reshape({2 * queries, points}).clone().set_requires_grad(true);
      auto reference = independent_leaf(direct);
      const auto direct_labels =
          (torch::arange(direct.numel(), options).reshape(direct.sizes()).remainder(2) == 0)
              .to(torch::kFloat32);
      const auto valid = torch::arange(2 * queries, options).remainder(2) == 0;
      const auto count = torch::tensor(3.F, options);
      const auto loss = [&](const torch::Tensor& input, bool traced) {
        return rfdetr::sigmoid_ce_loss(input, direct_labels, count, traced, valid) +
               rfdetr::dice_loss(input, direct_labels, count, traced, valid);
      };
      const auto compiled = loss(direct, true), eager = loss(reference, false);
      REQUIRE(torch::allclose(compiled, eager, 2e-5, 2e-5));
      compiled.backward();
      eager.backward();
      REQUIRE(torch::allclose(direct.grad(), reference.grad(), 2e-5, 2e-5));
      auto& cache = fixture.workspace.loss_cache();
      const std::array<const void*, 4> identities{
        cache.batch_sigmoid_ce.identity(), cache.batch_dice.identity(), cache.sigmoid_ce.identity(),
        cache.dice.identity()};
      if (recorded.front())
        CHECK(identities == recorded);
      else
        recorded = identities;
    }
  }
}
