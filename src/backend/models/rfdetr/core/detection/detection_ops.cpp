#include "detail/semantic_sampling.h"
#include "backend/ml/cuda/torch_autocast_scope.h"
#include <meta>
#include <variant>
#include "detection_ops.h"
#include "detail/detection_sampling.h"
#include "supervision/training_mask_loss.h"
#include <ATen/TensorIndexing.h>
#include <c10/cuda/CUDAGuard.h>
#include <c10/cuda/CUDAStream.h>
#include <cuda_runtime.h>
#include <torch/csrc/jit/api/function_impl.h>
#include <torch/csrc/jit/frontend/tracer.h>
#include <torch/nn/functional/activation.h>
#include <torch/nn/functional/loss.h>
#include <torch/nn/functional/upsampling.h>
#include <torch/nn/functional/vision.h>
#include <torch/script.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <limits>
#include <numeric>
#include <stdexcept>
#include <utility>
#include <vector>
#include "detail/detection_geometry.h"
#include "matching/detr_matcher_cuda.h"
#include "common/math/linear_assignment.h"
#include "matching/lsap_scratch.h"
#include "matching/matcher_workspace.h"
#include "keypoints/keypoint_ops.h"
#include "compilation/traced_loss_cache.h"
#include "common/system/execution_policy.h"
#include "common/system/numa_memory.h"
#include "frameworks/gpu/cuda/device_execution.h"
#include <span>
#include "supervision/training_mask_ops_cuda.h"
#include "common/system/numa_topology.h"
#include "supervision/criterion_terms.h"
#include "runtime.h"
#include "frameworks/gpu/cuda/cuda_error.h"
import mmltk.common.logging.mmltk_logging;
import mmltk.common.logging.profile_utils;
/// Provides functional sampling and reduction operations used by the detection criterion.
namespace F = torch::nn::functional;
/// Brings tensor indexing helpers into scope for paired prediction and target gathers.
using namespace torch::indexing;

namespace mmltk::backend::models::rfdetr {
/// Propagates CUDA failures from matcher transfers with their operation context.
using mmltk::frameworks::gpu::ensure_cuda_ok;

namespace {
/// Detects NaNs or infinities in a contiguous host float cost matrix.
bool has_nonfinite_values(const torch::Tensor& matrix) {
  const auto* data = matrix.data_ptr<float>();
  return matrix.numel() != 0 && std::any_of(data, data + matrix.numel(),
                                            [](float value) { return !std::isfinite(value); });
}

/// Offsets replacement costs from the finite range by one cost unit.
constexpr double kSanitizedCostMargin = 1.0;
/// Groups paired prediction and target index tensors by batch image.
using MatchIndices = std::vector<std::pair<torch::Tensor, torch::Tensor>>;

/// Borrows the active objective workspace or establishes scoped resources for a standalone
/// criterion call.
class MatcherAccess final {
public:
  /// Reuses the active matcher, rejects an incomplete runtime and otherwise chooses device-local
  /// placement.
  explicit MatcherAccess(const torch::Device& device) {
    if (auto* workspace = active_matcher_workspace()) {
      workspace_ = workspace;
      return;
    }
    if (active_runtime_context())
      throw std::logic_error(
          "RF-DETR criterion requires an objective workspace in the active runtime");
    const auto topology = mmltk::common::system::NumaTopology::Capture();
    const auto placement =
        device.is_cuda()
            ? mmltk::frameworks::gpu::resolve_device_execution(
                  device.index(), topology,
                  mmltk::common::system::bound_memory_node(
                      mmltk::common::system::capture_memory_policy()))
                  .placement
            : mmltk::common::system::resolve_placement(topology, topology.permitted_nodes.front());
    policy_.emplace(mmltk::common::system::ExecutionPolicyRequest{
      placement.cpus, {}, 0, placement.numa_node, -10, false});
    local_ = std::make_unique<MatcherWorkspace>(placement.numa_node);
    workspace_ = local_.get();
    scope_.emplace(nullptr, 0, workspace_);
  }

  /// Borrows the selected matcher workspace for this access object’s lifetime.
  MatcherWorkspace& get() { return *workspace_; }

private:
  /// Restores the caller’s execution placement after standalone matching.
  std::optional<mmltk::common::system::ScopedExecutionPolicy> policy_;
  /// Owns scratch and workers only when the caller supplied no runtime.
  std::unique_ptr<MatcherWorkspace> local_;
  /// Points to the selected active or locally constructed workspace.
  MatcherWorkspace* workspace_{};
  /// Publishes the temporary matcher to nested loss calls until access ends.
  std::optional<ScopedRuntimeContext> scope_;
};

/// Borrows the active matcher’s loss graphs and fails outside an objective workspace.
TracedLossOpCache& traced_loss_op_cache() {
  auto* workspace = active_matcher_workspace();
  if (!workspace)
    throw std::logic_error("criterion trace requires an active matcher workspace");
  return workspace->loss_cache();
}

/// Copies a span of index values into independently owned host int64 storage.
torch::Tensor make_cpu_int64_tensor(std::span<const int64_t> values) {
  auto tensor = torch::empty({static_cast<int64_t>(values.size())},
                             torch::TensorOptions().dtype(torch::kInt64).device(torch::kCPU));
  if (!values.empty()) {
    std::copy(values.begin(), values.end(), tensor.data_ptr<int64_t>());
  }
  return tensor;
}

/// Widens a strided two-dimensional host float matrix into contiguous double solver storage.
void copy_matcher_cost_to_double(const torch::Tensor& cost_cpu, const torch::Tensor& cost_double) {
  if (!cost_cpu.device().is_cpu() || cost_cpu.scalar_type() != torch::kFloat32 ||
      cost_cpu.dim() != 2)
    throw std::runtime_error("native RF-DETR matcher expects a 2D CPU float cost matrix");
  auto* output = cost_double.data_ptr<double>();
  const auto* input = cost_cpu.data_ptr<float>();
  for (int64_t row = 0; row < cost_cpu.size(0); ++row) {
    for (int64_t col = 0; col < cost_cpu.size(1); ++col)
      output[row * cost_cpu.size(1) + col] =
          input[row * cost_cpu.stride(0) + col * cost_cpu.stride(1)];
  }
}

/// Accepts a logits tensor and target tensor for an eager or traced loss.
using BinaryLossFn = std::function<torch::Tensor(const torch::Tensor&, const torch::Tensor&)>;
/// Accepts three tensor operands for objectives with separate positive and negative weights.
using TernaryLossFn =
    std::function<torch::Tensor(const torch::Tensor&, const torch::Tensor&, const torch::Tensor&)>;

/// Evaluates a three-input formula directly or through the selected lane-local graph.
torch::Tensor run_ternary_traced_or_direct(TracedLossOp<3> TracedLossOpCache::* cache_member,
                                           const char* class_name, const bool use_jit_traced,
                                           const TernaryLossFn& direct_fn,
                                           const torch::Tensor& first, const torch::Tensor& second,
                                           const torch::Tensor& third) {
  if (use_jit_traced) {
    auto& slot = traced_loss_op_cache().*cache_member;
    return slot.invoke(class_name, direct_fn, first, second, third);
  }
  return direct_fn(first, second, third);
}

/// Includes both scalar coefficients in the cache key when tracing a two-input loss.
torch::Tensor run_parametric_traced_or_direct(
    TracedParametricBinaryLossOp TracedLossOpCache::* cache_member, const char* class_name,
    const torch::Tensor& inputs, const torch::Tensor& targets, const double alpha,
    const double gamma, const bool use_jit_traced, const BinaryLossFn& direct_fn) {
  if (use_jit_traced) {
    auto& slot = traced_loss_op_cache().*cache_member;
    return slot.invoke(class_name, {alpha, gamma}, direct_fn, inputs, targets);
  }
  return direct_fn(inputs, targets);
}

/// Samples normalized mask coordinates with a dedicated CUDA path for float inputs and points.
torch::Tensor matcher_point_sample(const torch::Tensor& input, const torch::Tensor& point_coords,
                                   F::GridSampleFuncOptions::mode_t mode) {
  if (input.is_cuda() && input.scalar_type() == torch::kFloat32 &&
      point_coords.scalar_type() == torch::kFloat32) {
    return matcher_point_sample_cuda_forward(
        input.contiguous(), point_coords.contiguous(),
        std::holds_alternative<torch::enumtype::kNearest>(mode));
  }
  return point_sample(input, point_coords, mode);
}

/// Computes normalized sigmoid focal loss and skips class balancing for a negative alpha.
torch::Tensor sigmoid_focal_loss(const torch::Tensor& inputs, const torch::Tensor& targets,
                                 const torch::Tensor& num_boxes, double alpha, double gamma,
                                 bool use_jit_traced_loss_ops) {
  return run_parametric_traced_or_direct(
             &TracedLossOpCache::sigmoid_focal, "__torch__.NativeRfDetrSigmoidFocalLoss", inputs,
             targets, alpha, gamma, use_jit_traced_loss_ops,
             [alpha, gamma](const torch::Tensor& a, const torch::Tensor& b) {
               const auto prob = a.sigmoid();
               const auto ce_loss = binary_cross_entropy_with_logits_none(a, b);
               const auto p_t = prob * b + (1 - prob) * (1 - b);
               auto loss = ce_loss * torch::pow(1 - p_t, gamma);
               if (alpha >= 0.0) {
                 const auto alpha_t = alpha * b + (1 - alpha) * (1 - b);
                 loss = alpha_t * loss;
               }
               return loss.mean(1).sum();
             }) /
         num_boxes;
}

/// Weights positive cross-entropy by target quality and negative terms by the powered prediction
/// error.
torch::Tensor sigmoid_varifocal_loss(const torch::Tensor& inputs, const torch::Tensor& targets,
                                     const torch::Tensor& num_boxes, double alpha, double gamma,
                                     bool use_jit_traced_loss_ops) {
  return run_parametric_traced_or_direct(
             &TracedLossOpCache::sigmoid_varifocal, "__torch__.NativeRfDetrSigmoidVarifocalLoss",
             inputs, targets, alpha, gamma, use_jit_traced_loss_ops,
             [alpha, gamma](const torch::Tensor& a, const torch::Tensor& b) {
               const auto prob = a.sigmoid();
               const auto focal_weight =
                   b * b.gt(0.0).to(a.dtype()) +
                   (1 - alpha) * torch::pow((prob - b).abs(), gamma) * b.le(0.0).to(a.dtype());
               const auto ce_loss = binary_cross_entropy_with_logits_none(a, b);
               return (ce_loss * focal_weight).mean(1).sum();
             }) /
         num_boxes;
}

/// Scales binary cross-entropy by absolute probability error raised to the focusing exponent.
torch::Tensor position_supervised_loss(const torch::Tensor& inputs, const torch::Tensor& targets,
                                       const torch::Tensor& num_boxes, double alpha, double gamma,
                                       bool use_jit_traced_loss_ops) {
  return run_parametric_traced_or_direct(
             &TracedLossOpCache::position_supervised,
             "__torch__.NativeRfDetrPositionSupervisedLoss", inputs, targets, alpha, gamma,
             use_jit_traced_loss_ops,
             [alpha, gamma](const torch::Tensor& a, const torch::Tensor& b) {
               const auto prob = a.sigmoid();
               auto loss = binary_cross_entropy_with_logits_none(a, b) *
                           torch::pow((b - prob).abs(), gamma);
               if (alpha >= 0.0) {
                 const auto alpha_t =
                     alpha * b.gt(0.0).to(a.dtype()) + (1 - alpha) * b.le(0.0).to(a.dtype());
                 loss = alpha_t * loss;
               }
               return loss.mean(1).sum();
             }) /
         num_boxes;
}

/// Computes normalized binary cross-entropy using independent positive and negative weights.
torch::Tensor ia_bce_loss(const torch::Tensor& inputs, const torch::Tensor& pos_weights,
                          const torch::Tensor& neg_weights, const torch::Tensor& num_boxes,
                          bool use_jit_traced_loss_ops) {
  return run_ternary_traced_or_direct(
             &TracedLossOpCache::ia_bce, "__torch__.NativeRfDetrIaBceLoss", use_jit_traced_loss_ops,
             [](const torch::Tensor& a, const torch::Tensor& b, const torch::Tensor& c) {
               return (c * a - F::logsigmoid(a) * (b + c)).sum();
             },
             inputs, pos_weights, neg_weights) /
         num_boxes;
}

/// Returns the percentage of correct argmax labels or device-local zero for an empty target list.
torch::Tensor accuracy_top1(const torch::Tensor& output, const torch::Tensor& target) {
  if (target.numel() == 0) {
    return torch::zeros({}, torch::TensorOptions().dtype(torch::kFloat32).device(output.device()));
  }
  const auto topk = output.topk(1, 1, true, true);
  const auto pred = std::get<1>(topk).squeeze(1);
  const auto correct = pred.eq(target).to(torch::kFloat32).sum();
  return correct * (100.0 / static_cast<double>(target.size(0)));
}

/// Gathers matched class IDs as int64 on the requested device in assignment order.
torch::Tensor concat_target_labels(const PreparedTargets& targets,
                                   const MatcherLayerIndices& indices,
                                   const torch::Device& device) {
  return targets.all_labels.to(device, torch::kInt64).index({indices.global_targets});
}

/// Gathers matched center-format boxes as float32 in the same order as prediction indices.
torch::Tensor concat_target_boxes(const PreparedTargets& targets,
                                  const MatcherLayerIndices& indices, const torch::Device& device) {
  return targets.all_boxes.to(device, torch::kFloat32).index({indices.global_targets});
}

/// Checks that the optional packed mask inventory has defined bit storage.
bool has_target_masks(const PreparedTargets& targets) {
  return targets.packed_masks.has_value() && targets.packed_masks->bits.defined();
}

/// Selects matched dense masks or reconstructs the selected sparse predictions in assignment order.
torch::Tensor matched_pred_masks(const OutputLayer& layer, const MatcherLayerIndices& indices) {
  const auto& idx = indices.source;
  if (layer.pred_masks.has_value()) {
    const auto device = layer.pred_masks->device();
    return layer.pred_masks->index({
      idx.first.to(device, torch::kInt64, false, false),
      idx.second.to(device, torch::kInt64, false, false),
    });
  }
  if (!layer.sparse_pred_masks.has_value()) {
    throw std::runtime_error(
        "native RF-DETR mask projection requires pred_masks in the model outputs");
  }
  const auto& sparse = *layer.sparse_pred_masks;
  if (idx.first.numel() == 0) {
    return empty_sparse_pred_masks(sparse);
  }
  const auto& batch_indices_cpu = indices.cpu_source.first;
  const auto* batch_indices = batch_indices_cpu.data_ptr<int64_t>();
  std::vector<torch::Tensor> selected_masks;
  selected_masks.reserve(static_cast<size_t>(sparse.spatial_features.size(0)));
  int64_t begin = 0;
  while (begin < batch_indices_cpu.numel()) {
    const int64_t batch_index = batch_indices[begin];
    int64_t end = begin + 1;
    while (end < batch_indices_cpu.numel() && batch_indices[end] == batch_index) {
      ++end;
    }
    selected_masks.push_back(matched_sparse_pred_masks_for_batch(
        sparse, batch_index, idx.second.narrow(0, begin, end - begin)));
    begin = end;
  }
  if (selected_masks.size() == 1) {
    return selected_masks.front();
  }
  return torch::cat(selected_masks, 0);
}

/// Solves the rectangular minimum-cost assignment in reusable double scratch and reports invalid or
/// infeasible inputs.
void solve_linear_assignment(const torch::Tensor& cost_matrix_cpu, LsapScratch& scratch) {
  mmltk::common::logging::ScopedProfile profile_rfdetr_matcher_lsap{"rfdetr.matcher.lsap"};
  const int64_t rows = cost_matrix_cpu.size(0);
  const int64_t cols = cost_matrix_cpu.size(1);
  if (rows == 0 || cols == 0) {
    scratch.row_indices.clear();
    scratch.col_indices.clear();
    return;
  }
  if (!cost_matrix_cpu.device().is_cpu()) {
    throw std::runtime_error("native RF-DETR matcher solver expects a CPU cost matrix");
  }
  scratch.costs.resize(static_cast<std::size_t>(rows * cols));
  const auto matrix =
      torch::from_blob(scratch.costs.data(), {rows, cols},
                       torch::TensorOptions().dtype(torch::kDouble).device(torch::kCPU));
  {
    mmltk::common::logging::ScopedProfile profile_rfdetr_matcher_prepare_exact_cost{
      "rfdetr.matcher.prepare_exact_cost"};
    copy_matcher_cost_to_double(cost_matrix_cpu, matrix);
  }
  const int64_t assignment_size = std::min(rows, cols);
  scratch.row_indices.resize(static_cast<size_t>(assignment_size));
  scratch.col_indices.resize(static_cast<size_t>(assignment_size));
  const auto status = common::math::solve_rectangular_linear_sum_assignment(
      rows, cols, matrix.data_ptr<double>(), false, scratch.row_indices.data(),
      scratch.col_indices.data(), scratch.solver);
  if (status == common::math::RectangularLsApStatus::kInvalid) {
    throw std::runtime_error(
        "native RF-DETR matcher received invalid numeric entries in the cost matrix");
  }
  if (status == common::math::RectangularLsApStatus::kInfeasible) {
    throw std::runtime_error("native RF-DETR matcher received an infeasible cost matrix");
  }
}

/// Returns one empty pair of index tensors per target image when no assignments are possible.
MatchIndices empty_matcher_indices(const PreparedTargets& targets) {
  MatchIndices empty;
  empty.reserve(targets.batch_size);
  const auto options = torch::TensorOptions().dtype(torch::kInt64).device(torch::kCPU);
  for (size_t index = 0; index < targets.batch_size; ++index) {
    empty.emplace_back(torch::empty({0}, options), torch::empty({0}, options));
  }
  return empty;
}

/// Groups target attributes addressed by a shared matcher row index.
struct MatcherTargets {
  /// Stores class slots used to gather classification costs.
  torch::Tensor labels;
  /// Carries normalized target centers and extents for distance and overlap costs.
  torch::Tensor boxes;
  /// Holds optional joint targets for pose-aware matching.
  torch::Tensor keypoints;
};

/// Shares target preparation across layers while deferring dense reference costs until needed.
struct MatcherBatch {
  /// Borrows the objective settings governing all layers in this assignment.
  const DetectionConfig& config;
  /// Borrows per-image and group extents used to locate compact cost blocks.
  const MatcherBatchLayout& layout;
  /// References packed target masks when segmentation participates in assignment.
  const PackedTargetMasks* masks;
  /// Keeps targets indexed by original storage slot, including gaps between image ranges.
  MatcherTargets physical;
  /// Describes class-specific joint capacity only for keypoint matching.
  std::optional<KeypointTensorLayout> joints;
  /// Caches per-class joint counts on CUDA for pose cost kernels.
  torch::Tensor joint_counts;
  /// Maps each dense target column back to its original physical slot.
  torch::Tensor logical_indices;
  /// Holds contiguous logical targets for CPU matching or exceptional replay.
  MatcherTargets dense;

  /// Stages shared targets, checks keypoint availability and validates CPU cost coefficients.
  MatcherBatch(const DetectionConfig& configuration, const MatcherBatchLayout& batch_layout,
               const PreparedTargets& targets, const PackedTargetMasks* target_masks,
               const torch::Device& device, MatcherWorkspace& workspace)
      : config(configuration),
        layout(batch_layout),
        masks(target_masks),
        physical{targets.all_labels.to(device, torch::kInt64, false, false).contiguous(),
                 targets.all_boxes.to(device, torch::kFloat32, false, false).contiguous(),
                 {}} {
    if (!config.keypoints_per_class.empty()) {
      if (!targets.all_keypoints.defined())
        throw std::invalid_argument("keypoint matcher requires admitted predictions and targets");
      joints.emplace(config.keypoints_per_class);
      physical.keypoints = targets.all_keypoints.contiguous();
      if (device.is_cuda())
        joint_counts = workspace.keypoint_counts(joints->counts(), device);
    }
    // CUDA checks at the kernel boundary, including independent kernel callers.
    if (device.is_cpu()) {
      checked_cost_coefficient(config.focal_alpha, "matcher focal alpha");
      checked_cost_coefficient(config.set_cost_class, "matcher class cost");
      checked_cost_coefficient(config.set_cost_bbox, "matcher box cost");
      checked_cost_coefficient(config.set_cost_giou, "matcher generalized-IoU cost");
      CriterionSchema::visit_coefficients<DetectionConfig>(
          [&]<CriterionTerm, std::meta::info Field>(CriterionDomain domain) {
            if ((masks && domain == CriterionDomain::Masks) ||
                (joints && domain == CriterionDomain::Keypoints))
              checked_cost_coefficient(config.[:Field:], "matcher coefficient");
          });
    }
  }

  /// Gathers valid image ranges once in logical order for dense cost construction.
  void prepare_dense(const PreparedTargets& targets) {
    if (logical_indices.defined())
      return;
    std::vector<int64_t> indices;
    indices.reserve(layout.targets());
    for (size_t image = 0; image < targets.counts.size(); ++image)
      for (int64_t target = 0; target < targets.counts[image]; ++target)
        indices.push_back(targets.offsets[image] + target);
    logical_indices = make_cpu_int64_tensor(indices).to(physical.labels.device());
    dense.labels = physical.labels.index_select(0, logical_indices);
    dense.boxes = physical.boxes.index_select(0, logical_indices);
    if (joints)
      dense.keypoints = physical.keypoints.index_select(0, logical_indices);
  }
};

/// Evaluates dense or factorized predicted masks at the shared coordinates used by matching.
torch::Tensor sample_matcher_mask_logits(const OutputLayer& layer,
                                         const torch::Tensor& point_coords) {
  const auto num_points = point_coords.size(1);
  mmltk::common::logging::profile_set_value("rfdetr.matcher.mask_points",
                                            static_cast<size_t>(num_points));
  if (layer.pred_masks) {
    const auto masks = layer.pred_masks->flatten(0, 1);
    return matcher_point_sample(masks.unsqueeze(1),
                                point_coords.expand({masks.size(0), num_points, 2}),
                                torch::kBilinear)
        .squeeze(1)
        .view({layer.pred_logits.size(0), layer.pred_logits.size(1), num_points});
  }
  const auto& sparse = *layer.sparse_pred_masks;
  auto features = matcher_point_sample(
      sparse.spatial_features,
      point_coords.expand({sparse.spatial_features.size(0), num_points, 2}), torch::kBilinear);
  return torch::bmm(sparse.query_features.to(features.scalar_type()), features) +
         sparse.bias.to(features.dtype());
}

/// Builds float costs for every image query against the full logical target inventory.
torch::Tensor build_dense_matcher_cost(const OutputLayer& layer, const MatcherBatch& batch,
                                       const torch::Tensor& point_coords) {
  const auto& config = batch.config;
  const auto bs = layer.pred_logits.size(0);
  const auto num_queries = layer.pred_logits.size(1);
  const auto sampled =
      batch.masks ? sample_matcher_mask_logits(layer, point_coords) : torch::Tensor{};
  mmltk::backend::ml::cuda::TorchAutocastScope precision(false, torch::kFloat32);
  const double alpha = config.focal_alpha;
  const double gamma = 2.0;
  const auto flat_pred_logits = layer.pred_logits.flatten(0, 1).to(torch::kFloat32);
  const auto out_prob = flat_pred_logits.sigmoid();
  const auto out_bbox = layer.pred_boxes.flatten(0, 1).to(torch::kFloat32);
  const auto& tgt_ids = batch.dense.labels;
  const auto& tgt_bbox = batch.dense.boxes;
  torch::Tensor cost_giou;
  {
    mmltk::common::logging::ScopedProfile profile_rfdetr_matcher_cost_giou{
      "rfdetr.matcher.cost_giou"};
    cost_giou =
        -pairwise_generalized_box_iou(box_cxcywh_to_xyxy(out_bbox), box_cxcywh_to_xyxy(tgt_bbox));
  }
  torch::Tensor cost_class;
  {
    mmltk::common::logging::ScopedProfile profile_rfdetr_matcher_cost_class{
      "rfdetr.matcher.cost_class"};
    const auto neg_cost_class =
        (1 - alpha) * torch::pow(out_prob, gamma) * (-F::logsigmoid(-flat_pred_logits));
    const auto pos_cost_class =
        alpha * torch::pow(1 - out_prob, gamma) * (-F::logsigmoid(flat_pred_logits));
    cost_class =
        pos_cost_class.index({Slice(), tgt_ids}) - neg_cost_class.index({Slice(), tgt_ids});
  }
  torch::Tensor cost_bbox;
  {
    mmltk::common::logging::ScopedProfile profile_rfdetr_matcher_cost_bbox{
      "rfdetr.matcher.cost_bbox"};
    cost_bbox = torch::cdist(out_bbox, tgt_bbox, 1.0);
  }
  auto cost = config.set_cost_bbox * cost_bbox + config.set_cost_class * cost_class +
              config.set_cost_giou * cost_giou;
  if (batch.masks) {
    mmltk::common::logging::ScopedProfile profile_rfdetr_matcher_cost_masks{
      "rfdetr.matcher.cost_masks"};
    const auto pred_masks_logits = sampled.flatten(0, 1).to(torch::kFloat32);
    const auto tgt_masks_flat = sample_target_masks(*batch.masks, batch.logical_indices,
                                                    point_coords, "native RF-DETR mask matcher")
                                    .to(pred_masks_logits.dtype());
    cost = cost +
           config.mask_ce_loss_coef * batch_sigmoid_ce_loss(pred_masks_logits, tgt_masks_flat,
                                                            config.use_jit_traced_loss_ops) +
           config.mask_dice_loss_coef *
               batch_dice_loss(pred_masks_logits, tgt_masks_flat, config.use_jit_traced_loss_ops);
  }
  if (batch.joints) {
    const auto terms = keypoint_matching_cost(
        layer.pred_keypoints->to(torch::kFloat32), batch.dense.keypoints, tgt_ids,
        tgt_bbox.select(1, 2) * tgt_bbox.select(1, 3), *batch.joints);
    cost = add_keypoint_matching_cost(cost.reshape(terms.l1.sizes()), terms, config).flatten(0, 1);
  }
  return cost.reshape({bs, num_queries, batch.layout.targets()}).to(torch::kFloat32);
}

/// Uses prepared device offsets and counts when available or copies the host ranges to the selected
/// device.
std::pair<torch::Tensor, torch::Tensor> target_metadata_on_device(const PreparedTargets& targets,
                                                                  const torch::Device& device) {
  if (targets.target_offsets.defined() && targets.target_counts.defined() &&
      targets.target_offsets.device() == device && targets.target_counts.device() == device) {
    return {targets.target_offsets, targets.target_counts};
  }
  const auto options = torch::TensorOptions().dtype(torch::kInt64).device(device);
  return {torch::tensor(targets.offsets, options), torch::tensor(targets.counts, options)};
}

/// Writes only the admitted per-image assignment costs into caller-supplied CUDA storage.
void build_cuda_matcher_cost_into(const OutputLayer& layer, const MatcherBatch& batch,
                                  const torch::Tensor& target_indices,
                                  const torch::Tensor& compact_cost,
                                  const torch::Tensor& target_offsets,
                                  const torch::Tensor& target_counts,
                                  const torch::Tensor& output_offsets,
                                  const torch::Tensor& point_coords) {
  const auto& config = batch.config;
  const auto& targets = batch.physical;
  const auto& layout = batch.layout;
  pairwise_detection_cost_cuda_out(compact_cost, layer.pred_logits.contiguous(),
                                   layer.pred_boxes.contiguous(), targets.labels, targets.boxes,
                                   target_offsets, target_counts, output_offsets,
                                   layout.max_queries, layout.max_targets, config.set_cost_class,
                                   config.set_cost_bbox, config.set_cost_giou, config.focal_alpha);
  if (batch.joints) {
    pairwise_keypoint_cost_cuda_add_(
        compact_cost, layer.pred_keypoints->contiguous(), targets.keypoints, targets.labels,
        targets.boxes, batch.joint_counts, target_offsets, target_counts, output_offsets,
        layout.max_queries, layout.max_targets, batch.joints->maximum_joints(),
        config.keypoint_l1_loss_coef, config.keypoint_findable_loss_coef,
        config.keypoint_visible_loss_coef, config.keypoint_nll_loss_coef);
  }
  if (!batch.masks)
    return;
  mmltk::common::logging::ScopedProfile profile_rfdetr_matcher_cost_masks{
    "rfdetr.matcher.cost_masks"};
  const auto pred_masks_logits = sample_matcher_mask_logits(layer, point_coords);
  const auto target_masks =
      sample_target_masks(*batch.masks, target_indices, point_coords, "native RF-DETR mask matcher")
          .to(torch::kFloat32)
          .contiguous();
  pairwise_mask_cost_cuda_add_(compact_cost, pred_masks_logits.contiguous(), target_masks,
                               target_offsets, target_counts, output_offsets, layout.max_queries,
                               layout.max_targets, config.mask_ce_loss_coef,
                               config.mask_dice_loss_coef);
}

/// Solves a CPU cost block for an image’s query groups and records their assignments.
void solve_matcher_indices_for_batch_cpu(const torch::Tensor& batch_cost_cpu, int64_t group_detr,
                                         LsapScratch& scratch, MatchIndices::value_type& result) {
  const int64_t num_queries = batch_cost_cpu.size(0);
  const int64_t group_queries = num_queries / group_detr;
  const int64_t target_count = batch_cost_cpu.size(1);
  if (target_count == 0) {
    return;
  }
  const int64_t group_assignment_size = result.first.numel() / group_detr;
  scratch.ensure_assignment_capacity(group_assignment_size, group_assignment_size * group_detr);
  scratch.batch_rows.clear();
  scratch.batch_cols.clear();
  {
    mmltk::common::logging::ScopedProfile profile_rfdetr_matcher_solve_groups{
      "rfdetr.matcher.solve_groups"};
    for (int64_t group_index = 0; group_index < group_detr; ++group_index) {
      auto group_cost = batch_cost_cpu.narrow(0, group_index * group_queries, group_queries);
      solve_linear_assignment(group_cost, scratch);
      for (const int64_t row : scratch.row_indices) {
        scratch.batch_rows.push_back(row + group_index * group_queries);
      }
      scratch.batch_cols.insert(scratch.batch_cols.end(), scratch.col_indices.begin(),
                                scratch.col_indices.end());
    }
  }
  std::ranges::copy(scratch.batch_rows, result.first.data_ptr<int64_t>());
  std::ranges::copy(scratch.batch_cols, result.second.data_ptr<int64_t>());
}

/// Matches all layers against shared targets and reconstructs nonfinite CUDA costs using the
/// original sampled points.
std::vector<MatchIndices> compute_matcher_indices_for_layers(
    const std::vector<const OutputLayer*>& layers, const PreparedTargets& targets,
    const DetectionConfig& config, int64_t group_detr, MatcherWorkspace& workspace,
    std::span<const LayerMaskSamples> samples = {}) {
  mmltk::common::logging::ScopedProfile profile_rfdetr_matcher_total{"rfdetr.matcher.total"};
  torch::NoGradGuard no_grad;
  if (layers.empty()) {
    return {};
  }
  if (!samples.empty() && samples.size() != layers.size())
    throw std::invalid_argument("mask sample layer count does not match outputs");
  if (group_detr <= 0)
    throw std::invalid_argument("matcher group count must be positive");
  const auto bs = layers.front()->pred_logits.size(0);
  const auto device = layers.front()->pred_logits.device();
  if (!std::cmp_equal(bs, targets.batch_size)) {
    throw std::runtime_error("target batch size does not match RF-DETR output batch size");
  }
  if (targets.counts.size() != static_cast<size_t>(bs) ||
      targets.offsets.size() != targets.counts.size())
    throw std::invalid_argument("matcher target metadata does not match batch size");
  const auto available_targets = targets.all_labels.defined() ? targets.all_labels.numel() : 0;
  const PackedTargetMasks* masks = config.include_masks && has_target_masks(targets)
                                       ? &require_target_masks(targets, "matcher")
                                       : nullptr;
  if (masks) {
    validate_packed_mask_extent(*masks, "matcher");
    if (masks->bits.size(0) < available_targets)
      throw std::invalid_argument("matcher packed masks do not cover the target inventory");
  }
  bool any_targets = false;
  for (size_t image = 0; image < targets.counts.size(); ++image) {
    const auto count = targets.counts[image], offset = targets.offsets[image];
    if (count < 0 || offset < 0 || offset > available_targets || count > available_targets - offset)
      throw std::invalid_argument("matcher target range is invalid");
    any_targets |= count > 0;
  }
  std::vector<int64_t> layer_query_counts;
  layer_query_counts.reserve(layers.size());
  for (const auto& layer : layers) {
    const int64_t layer_queries = layer->pred_logits.size(1);
    if (layer->pred_logits.size(0) != bs) {
      throw std::runtime_error(
          "native RF-DETR batched matcher requires identical layer batch sizes");
    }
    if (layer->pred_logits.device() != device) {
      throw std::runtime_error(
          "native RF-DETR batched matcher requires all layers on the same device");
    }
    if (any_targets && !config.keypoints_per_class.empty() && !layer->pred_keypoints)
      throw std::invalid_argument("keypoint matcher requires admitted predictions and targets");
    layer_query_counts.push_back(layer_queries);
  }
  const auto& layout =
      device.is_cuda() && any_targets
          ? workspace.prepare_cost(layer_query_counts, targets.counts, device, group_detr)
          : workspace.prepare_dense(layer_query_counts, targets.counts, group_detr);
  mmltk::common::logging::profile_add_value("rfdetr.matcher.batch_size", bs);
  mmltk::common::logging::profile_add_value("rfdetr.matcher.num_queries", layout.max_queries);
  mmltk::common::logging::profile_add_value("rfdetr.matcher.total_targets", layout.targets());
  mmltk::common::logging::profile_set_value("rfdetr.matcher.layer_count",
                                            static_cast<size_t>(layers.size()));
  if (!any_targets)
    return std::vector<MatchIndices>(layers.size(), empty_matcher_indices(targets));
  MatcherBatch batch(config, layout, targets, masks, device, workspace);
  std::vector<torch::Tensor> dense_cpu_costs;
  std::vector<torch::Tensor> retained_coords(layers.size());
  if (masks || (config.include_masks && targets.sampling_keys.defined())) {
    for (std::size_t i = 0; i < layers.size(); ++i) {
      const auto& layer = *layers[i];
      if (!layer.pred_masks && !layer.sparse_pred_masks)
        throw std::runtime_error(
            "native RF-DETR mask matcher requires pred_masks in the model outputs");
      const auto& spatial =
          layer.pred_masks ? *layer.pred_masks : layer.sparse_pred_masks->spatial_features;
      const auto count = mask_sample_count(spatial, config.mask_point_sample_ratio);
      const auto supplied = samples.empty() ? torch::Tensor{} : samples[i].matcher;
      retained_coords[i] =
          !supplied.defined() && targets.sampling_keys.defined()
              ? semantic_coordinates(targets.microbatch_key, count, 0x4d41544348ULL + i, device)
              : mask_coordinates(supplied, 1, count, device);
    }
  }
  auto dense_cost = [&](size_t i) {
    batch.prepare_dense(targets);
    return build_dense_matcher_cost(*layers[i], batch, retained_coords[i]).to(torch::kCPU);
  };
  if (device.is_cuda()) {
    auto& scratch = workspace;
    auto [target_offsets, target_counts] = target_metadata_on_device(targets, device);
    target_offsets = target_offsets.contiguous();
    target_counts = target_counts.contiguous();
    const auto output_offsets = scratch.output_offsets(targets.offsets, target_offsets);
    torch::Tensor target_indices;
    if (masks)
      target_indices = targets.target_indices.defined() && targets.target_indices.device() == device
                           ? targets.target_indices
                           : torch::arange(available_targets, target_offsets.options());
    for (size_t i = 0; i < layers.size(); ++i) {
      build_cuda_matcher_cost_into(*layers[i], batch, target_indices,
                                   scratch.device_layer(static_cast<int64_t>(i)), target_offsets,
                                   target_counts, output_offsets, retained_coords[i]);
    }
    {
      mmltk::common::logging::ScopedProfile profile_rfdetr_matcher_cost_to_cpu{
        "rfdetr.matcher.cost_to_cpu"};
      (void)scratch.read_cost();
    }
  } else {
    dense_cpu_costs.reserve(layers.size());
    for (size_t i = 0; i < layers.size(); ++i) {
      dense_cpu_costs.push_back(dense_cost(i));
    }
  }
  // The reference sanitizes the full BQ-by-sum(T) domain before slicing.
  // Ordinary compact CUDA costs need no second transfer. Only a nonfinite
  // admitted entry reconstructs the exceptional layer with its original samples.
  for (size_t layer_index = 0; layer_index < layers.size(); ++layer_index) {
    bool exceptional = false;
    if (device.is_cuda()) {
      for (int64_t image = 0; image < bs && !exceptional; ++image) {
        const auto matrix = workspace.cpu_matrix(static_cast<int64_t>(layer_index), image);
        exceptional = has_nonfinite_values(matrix);
      }
    } else {
      const auto& matrix = dense_cpu_costs[layer_index];
      exceptional = has_nonfinite_values(matrix);
    }
    if (!exceptional)
      continue;
    auto full = device.is_cuda() ? dense_cost(layer_index) : dense_cpu_costs[layer_index];
    auto* values = full.data_ptr<float>();
    float maximum = -std::numeric_limits<float>::infinity(), magnitude = 0.0f;
    bool finite = false;
    for (int64_t index = 0; index < full.numel(); ++index) {
      if (!std::isfinite(values[index]))
        continue;
      finite = true;
      maximum = std::max(maximum, values[index]);
      magnitude = std::max(magnitude, std::abs(values[index]));
    }
    const float candidate = maximum + magnitude + static_cast<float>(kSanitizedCostMargin);
    const float sentinel =
        finite && std::isfinite(candidate) ? candidate : std::numeric_limits<float>::max();
    if (device.is_cuda()) {
      for (int64_t image = 0; image < bs; ++image) {
        auto matrix = workspace.cpu_matrix(static_cast<int64_t>(layer_index), image);
        auto* data = matrix.data_ptr<float>();
        for (int64_t index = 0; index < matrix.numel(); ++index)
          if (!std::isfinite(data[index]))
            data[index] = sentinel;
      }
    } else {
      for (int64_t index = 0; index < full.numel(); ++index)
        if (!std::isfinite(values[index]))
          values[index] = sentinel;
    }
  }
  const auto cpu_indices = workspace.cpu_indices(layout.assignment_prefixes.back());
  std::vector<MatchIndices> all_indices(layers.size());
  const auto task_count = static_cast<int64_t>(layout.assignment_prefixes.size() - 1);
  for (int64_t task = 0; task < task_count; ++task) {
    auto& layer = all_indices[task / bs];
    if (task % bs == 0)
      layer.reserve(targets.batch_size);
    const auto offset = layout.assignment_prefixes[task];
    const auto size = layout.assignment_prefixes[task + 1] - offset;
    layer.emplace_back(cpu_indices.select(0, 0).narrow(0, offset, size),
                       cpu_indices.select(0, 1).narrow(0, offset, size));
  }
  auto* const runtime = active_runtime_context();
  auto* const worker_pool =
      runtime && runtime->has_objective_workspaces() ? &runtime->cpu_pool() : nullptr;
  auto solve_tasks = [&](int64_t begin, int64_t end) {
    auto& scratch = worker_pool ? runtime->solver_workspace() : workspace.solver();
    for (int64_t task = begin; task < end; ++task) {
      const size_t layer_index = static_cast<size_t>(task / bs);
      const size_t batch_index = static_cast<size_t>(task % bs);
      const int64_t target_count = targets.counts[batch_index];
      if (target_count == 0) {
        continue;
      }
      torch::Tensor batch_cost_cpu;
      if (device.is_cuda()) {
        batch_cost_cpu = workspace.cpu_matrix(static_cast<int64_t>(layer_index),
                                              static_cast<int64_t>(batch_index));
      } else {
        batch_cost_cpu = dense_cpu_costs[layer_index]
                             .select(0, static_cast<int64_t>(batch_index))
                             .narrow(1, layout.target_prefixes[batch_index], target_count);
      }
      solve_matcher_indices_for_batch_cpu(batch_cost_cpu, group_detr, scratch,
                                          all_indices[layer_index][batch_index]);
    }
  };
  if (worker_pool != nullptr) {
    worker_pool->parallel_for<int64_t>(0, task_count, static_cast<int>(worker_pool->size()),
                                       solve_tasks);
  } else {
    solve_tasks(0, task_count);
  }
  return all_indices;
}

/// Obtains per-image assignments for one output layer through the active or temporary matcher.
MatchIndices compute_matcher_indices(const OutputLayer& layer, const PreparedTargets& targets,
                                     const DetectionConfig& config, int64_t group_detr) {
  std::vector<const OutputLayer*> layers = {&layer};
  MatcherAccess access(layer.pred_logits.device());
  return compute_matcher_indices_for_layers(layers, targets, config, group_detr, access.get())
      .front();
}

/// Returns detached IoUs of corresponding positive query and target boxes for classification
/// weighting.
torch::Tensor matched_pos_ious(const OutputLayer& layer, const PreparedTargets& targets,
                               const MatcherLayerIndices& indices,
                               const std::pair<torch::Tensor, torch::Tensor>& idx,
                               const torch::Device& device) {
  const auto src_boxes = layer.pred_boxes.index({idx.first, idx.second});
  const auto target_boxes = concat_target_boxes(targets, indices, device);
  return aligned_box_iou(box_cxcywh_to_xyxy(src_boxes.detach()), box_cxcywh_to_xyxy(target_boxes))
      .detach();
}

/// Scatters quality scores into the matched class slots of an otherwise zero target tensor.
torch::Tensor iou_weighted_class_targets(const torch::Tensor& src_logits,
                                         const torch::Tensor& pos_ious,
                                         const std::pair<torch::Tensor, torch::Tensor>& idx,
                                         const torch::Tensor& target_classes_o,
                                         int64_t num_classes) {
  auto cls_targets =
      torch::zeros({src_logits.size(0), src_logits.size(1), num_classes}, src_logits.options());
  cls_targets.index_put_({idx.first, idx.second, target_classes_o},
                         pos_ious.to(cls_targets.dtype()));
  return cls_targets;
}

/// Populates classification losses and optionally accumulates main-layer error statistics from
/// matched logits.
void loss_labels(CriterionTensors& losses, const OutputLayer& layer, const PreparedTargets& targets,
                 const MatcherLayerIndices& indices, const DetectionConfig& config,
                 const torch::Tensor& num_boxes, bool main_output,
                 DetectionStatisticsPacket::Tensors* statistics = nullptr) {
  mmltk::common::logging::ScopedProfile profile_rfdetr_criterion_loss_labels{
    "rfdetr.criterion.loss_labels"};
  const auto src_logits = layer.pred_logits;
  const auto device = src_logits.device();
  const auto idx = indices.source;
  const auto target_classes_o = concat_target_labels(targets, indices, device);
  torch::Tensor loss_ce;
  if (config.ia_bce_loss) {
    const double alpha = config.focal_alpha;
    const double gamma = 2.0;
    const auto pos_ious = matched_pos_ious(layer, targets, indices, idx, device);
    const auto prob = src_logits.sigmoid();
    auto pos_weights = torch::zeros_like(src_logits);
    auto neg_weights = torch::pow(prob, gamma);
    auto t = torch::pow(prob.index({idx.first, idx.second, target_classes_o}), alpha) *
             torch::pow(pos_ious, 1 - alpha);
    t = torch::clamp(t, 0.01).detach();
    pos_weights.index_put_({idx.first, idx.second, target_classes_o}, t.to(pos_weights.dtype()));
    const auto neg_update = 1 - t.to(neg_weights.dtype());
    neg_weights.index_put_({idx.first, idx.second, target_classes_o}, neg_update);
    loss_ce = ia_bce_loss(src_logits, pos_weights, neg_weights, num_boxes,
                          config.use_jit_traced_loss_ops);
  } else if (config.use_position_supervised_loss) {
    const auto pos_ious = matched_pos_ious(layer, targets, indices, idx, device);
    auto cls_targets =
        iou_weighted_class_targets(src_logits, pos_ious, idx, target_classes_o, config.num_classes);
    cls_targets =
        cls_targets / (cls_targets.view({cls_targets.size(0), -1, 1}).amax(1, true) + 1e-8f);
    loss_ce = position_supervised_loss(src_logits, cls_targets, num_boxes, config.focal_alpha, 2.0,
                                       config.use_jit_traced_loss_ops) *
              src_logits.size(1);
  } else if (config.use_varifocal_loss) {
    const auto pos_ious = matched_pos_ious(layer, targets, indices, idx, device);
    const auto cls_targets =
        iou_weighted_class_targets(src_logits, pos_ious, idx, target_classes_o, config.num_classes);
    loss_ce = sigmoid_varifocal_loss(src_logits, cls_targets, num_boxes, config.focal_alpha, 2.0,
                                     config.use_jit_traced_loss_ops) *
              src_logits.size(1);
  } else {
    auto target_classes = torch::full({src_logits.size(0), src_logits.size(1)}, config.num_classes,
                                      torch::TensorOptions().dtype(torch::kInt64).device(device));
    target_classes.index_put_({idx.first, idx.second}, target_classes_o);
    auto target_classes_onehot = torch::zeros(
        {src_logits.size(0), src_logits.size(1), src_logits.size(2) + 1}, src_logits.options());
    target_classes_onehot.scatter_(
        2, target_classes.unsqueeze(-1),
        torch::ones(target_classes.unsqueeze(-1).sizes(), target_classes_onehot.options()));
    target_classes_onehot = target_classes_onehot.index({Slice(), Slice(), Slice(None, -1)});
    loss_ce = sigmoid_focal_loss(src_logits, target_classes_onehot, num_boxes, config.focal_alpha,
                                 2.0, config.use_jit_traced_loss_ops) *
              src_logits.size(1);
  }
  losses[CriterionTerm::classification] = loss_ce;
  if (main_output) {
    const auto matched_logits = src_logits.index({idx.first, idx.second});
    losses[CriterionTerm::class_error] = 100.0 - accuracy_top1(matched_logits, target_classes_o);
    if (statistics) {
      const auto matched_count =
          torch::full({}, target_classes_o.numel(), src_logits.options().dtype(torch::kFloat32));
      DetectionStatisticsPacket::set<^^DetectionSufficientStatistics::matched_count>(*statistics,
                                                                                     matched_count);
      DetectionStatisticsPacket::set<^^DetectionSufficientStatistics::class_error_sum>(
          *statistics, losses[CriterionTerm::class_error] * matched_count);
    }
  }
}

/// Measures absolute per-image count errors and optionally records their sum and image denominator.
void loss_cardinality(CriterionTensors& losses, const OutputLayer& layer,
                      const PreparedTargets& targets,
                      DetectionStatisticsPacket::Tensors* statistics = nullptr) {
  mmltk::common::logging::ScopedProfile profile_rfdetr_criterion_loss_cardinality{
    "rfdetr.criterion.loss_cardinality"};
  const auto pred_logits = layer.pred_logits;
  const auto target_lengths = targets.target_counts.defined()
                                  ? targets.target_counts.to(pred_logits.device())
                                  : make_cpu_int64_tensor(targets.counts)
                                        .to(pred_logits.device(), torch::kInt64, false, false);
  losses[CriterionTerm::cardinality_error] = cardinality_error(pred_logits, target_lengths);
  if (statistics) {
    const auto image_count =
        torch::full({}, pred_logits.size(0), pred_logits.options().dtype(torch::kFloat32));
    DetectionStatisticsPacket::set<^^DetectionSufficientStatistics::image_count>(*statistics,
                                                                                 image_count);
    DetectionStatisticsPacket::set<^^DetectionSufficientStatistics::cardinality_error_sum>(
        *statistics, losses[CriterionTerm::cardinality_error] * image_count);
  }
}

/// Accumulates matched box L1 and generalized IoU terms using the supplied normalization.
void loss_boxes(CriterionTensors& losses, const OutputLayer& layer, const PreparedTargets& targets,
                const MatcherLayerIndices& indices, const torch::Tensor& num_boxes) {
  mmltk::common::logging::ScopedProfile profile_rfdetr_criterion_loss_boxes{
    "rfdetr.criterion.loss_boxes"};
  const auto device = layer.pred_boxes.device();
  const auto idx = indices.source;
  const auto src_boxes = layer.pred_boxes.index({idx.first, idx.second});
  const auto target_boxes = concat_target_boxes(targets, indices, device);
  const auto loss_bbox = F::l1_loss(
      src_boxes, target_boxes, torch::nn::functional::L1LossFuncOptions().reduction(torch::kNone));
  losses[CriterionTerm::l1] = loss_bbox.sum() / num_boxes;
  const auto loss_giou = 1 - aligned_generalized_box_iou(box_cxcywh_to_xyxy(src_boxes),
                                                         box_cxcywh_to_xyxy(target_boxes));
  losses[CriterionTerm::giou] = loss_giou.sum() / num_boxes;
}

/// Computes sampled mask cross-entropy and Dice losses with optional retention of the exact
/// selected operands.
void loss_masks(CriterionTensors& losses, const OutputLayer& layer, const PreparedTargets& targets,
                const MatcherLayerIndices& indices, const DetectionConfig& config,
                const torch::Tensor& num_boxes, const LayerMaskSamples& samples,
                std::size_t layer_index, MaskLossObservation* observation) {
  mmltk::common::logging::ScopedProfile profile_rfdetr_criterion_loss_masks{
    "rfdetr.criterion.loss_masks"};
  const auto idx = indices.source;
  if (idx.first.numel() == 0) {
    const auto zero =
        layer.pred_masks.has_value() ? layer.pred_masks->index({idx.first, idx.second}).sum()
        : layer.sparse_pred_masks.has_value()
            ? (layer.sparse_pred_masks->spatial_features.sum() +
               layer.sparse_pred_masks->query_features.sum() +
               layer.sparse_pred_masks->bias.sum()) *
                  0.0
            : throw std::runtime_error("native RF-DETR empty mask loss requires mask outputs");
    losses[CriterionTerm::mask_ce] = zero;
    losses[CriterionTerm::mask_dice] = zero;
    return;
  }
  auto src_masks = matched_pred_masks(layer, indices);
  if (src_masks.numel() == 0) {
    losses[CriterionTerm::mask_ce] = src_masks.sum();
    losses[CriterionTerm::mask_dice] = src_masks.sum();
    return;
  }
  mmltk::common::logging::profile_add_value("rfdetr.criterion.matched_pairs", idx.first.size(0));
  mmltk::common::logging::profile_set_value(
      "rfdetr.criterion.mask_points",
      static_cast<size_t>(direct_mask_point_count(src_masks, config.mask_point_sample_ratio)));
  std::optional<DirectMaskRandomSeeds> seeds;
  if (targets.sampling_keys.defined())
    seeds = DirectMaskRandomSeeds{
      0x43414e44ULL + layer_index, 0x52454d41ULL + layer_index,
      torch::bitwise_xor(targets.sampling_keys.index_select(0, indices.global_targets),
                         idx.second * 0x45d9f3b)};
  const auto sampled = sample_direct_masks(src_masks, targets, indices.global_targets,
                                           config.mask_point_sample_ratio, samples, seeds);
  if (observation) {
    *observation = {idx.first,
                    idx.second,
                    indices.global_targets,
                    {sampled.logits.detach(), sampled.targets, sampled.coordinates}};
  }
  const auto& point_logits = sampled.logits;
  const auto& point_labels = sampled.targets;
  losses[CriterionTerm::mask_ce] =
      sigmoid_ce_loss(point_logits, point_labels, num_boxes, config.use_jit_traced_loss_ops);
  losses[CriterionTerm::mask_dice] =
      dice_loss(point_logits, point_labels, num_boxes, config.use_jit_traced_loss_ops);
}

/// Computes supervised pose terms for matched instances and requires both prediction and target
/// joints.
void loss_keypoints(CriterionTensors& losses, const OutputLayer& layer,
                    const PreparedTargets& targets, const MatcherLayerIndices& indices,
                    const DetectionConfig& config, const torch::Tensor& normalizer) {
  if (!layer.pred_keypoints || !targets.all_keypoints.defined())
    throw std::invalid_argument("keypoint criterion requires admitted predictions and targets");
  const auto source = layer.pred_keypoints->index({indices.source.first, indices.source.second});
  const auto boxes = targets.all_boxes.index_select(0, indices.global_targets);
  const auto terms = keypoint_losses(
      source, targets.all_keypoints.index_select(0, indices.global_targets),
      targets.all_labels.index_select(0, indices.global_targets),
      boxes.select(1, 2) * boxes.select(1, 3), KeypointTensorLayout(config.keypoints_per_class));
  losses[CriterionTerm::keypoint_l1] = terms.l1.sum() / normalizer;
  losses[CriterionTerm::keypoint_findable] = terms.findable.sum() / normalizer;
  losses[CriterionTerm::keypoint_visible] = terms.visible.sum() / normalizer;
  losses[CriterionTerm::keypoint_nll] = terms.nll.sum() / normalizer;
}
}  // namespace

torch::Tensor cardinality_error(const torch::Tensor& logits, const torch::Tensor& target_counts) {
  torch::NoGradGuard no_grad;
  const auto confident_queries = std::get<0>(logits.sigmoid().max(-1)).gt(0.5).sum(1);
  return F::l1_loss(confident_queries.to(torch::kFloat32), target_counts.to(torch::kFloat32));
}

std::vector<std::pair<torch::Tensor, torch::Tensor>> matcher_indices(const ModelOutputs& outputs,
                                                                     const PreparedTargets& targets,
                                                                     const DetectionConfig& config,
                                                                     bool training_mode) {
  mmltk::common::logging::ScopedProfile profile_rfdetr_matcher_public{"rfdetr.matcher.public"};
  return compute_matcher_indices(outputs.main, targets, config,
                                 training_mode ? config.group_detr : 1);
}

std::vector<std::pair<torch::Tensor, torch::Tensor>> matcher_indices(
    const ModelOutputs& outputs, const PreparedTargets& targets, const DetectionConfig& config,
    bool training_mode, const LayerMaskSamples& samples) {
  MatcherAccess access(outputs.main.pred_logits.device());
  return compute_matcher_indices_for_layers({&outputs.main}, targets, config,
                                            training_mode ? config.group_detr : 1, access.get(),
                                            {&samples, 1})
      .front();
}

CriterionResult detection_loss_terms(const ModelOutputs& outputs, const PreparedTargets& targets,
                                     const DetectionConfig& config, bool training_mode,
                                     bool distributed_enabled,
                                     const AllReduceTensorFn& distributed_all_reduce,
                                     DetectionStatisticsPacket::Tensors* statistics) {
  mmltk::common::logging::ScopedProfile profile_rfdetr_criterion_total{"rfdetr.criterion.total"};
  const int64_t group_detr = training_mode ? config.group_detr : 1;
  int64_t num_boxes_int = 0;
  for (const auto count : targets.counts) {
    num_boxes_int += count;
  }
  if (!config.sum_group_losses) {
    num_boxes_int *= group_detr;
  }
  mmltk::common::logging::profile_add_value("rfdetr.criterion.num_boxes", num_boxes_int);
  auto num_boxes = torch::full(
      {}, static_cast<double>(num_boxes_int),
      torch::TensorOptions().dtype(torch::kFloat32).device(outputs.main.pred_logits.device()));
  if (distributed_enabled && distributed_all_reduce) {
    distributed_all_reduce(num_boxes);
  }
  const auto num_boxes_value = torch::clamp_min(num_boxes, 1.0);
  return detection_loss_terms(outputs, targets, config, training_mode, num_boxes_value, statistics);
}

CriterionResult detection_loss_terms(const ModelOutputs& outputs, const PreparedTargets& targets,
                                     const DetectionConfig& config, bool training_mode,
                                     double num_boxes_value,
                                     DetectionStatisticsPacket::Tensors* statistics) {
  return detection_loss_terms(
      outputs, targets, config, training_mode,
      torch::full(
          {}, num_boxes_value,
          torch::TensorOptions().dtype(torch::kFloat32).device(outputs.main.pred_logits.device())),
      statistics);
}

CriterionResult detection_loss_terms(const ModelOutputs& outputs, const PreparedTargets& targets,
                                     const DetectionConfig& config, bool training_mode,
                                     const torch::Tensor& num_boxes_value,
                                     DetectionStatisticsPacket::Tensors* statistics) {
  return detection_loss_terms(outputs, targets, config, training_mode, num_boxes_value, {},
                              statistics);
}

CriterionResult detection_loss_terms(const ModelOutputs& outputs, const PreparedTargets& targets,
                                     const DetectionConfig& config, bool training_mode,
                                     const torch::Tensor& num_boxes_value,
                                     std::span<const LayerMaskSamples> samples,
                                     DetectionStatisticsPacket::Tensors* statistics,
                                     std::vector<MaskLossObservation>* observation) {
  mmltk::common::logging::ScopedProfile profile_rfdetr_criterion_total_resolved_num_boxes{
    "rfdetr.criterion.total_resolved_num_boxes"};
  const int64_t group_detr = training_mode ? config.group_detr : 1;
  const auto matcher_layers = outputs.ordinary_layers();
  if (observation)
    observation->resize(matcher_layers.size());
  MatcherAccess access(outputs.main.pred_logits.device());
  const auto cpu_indices = compute_matcher_indices_for_layers(matcher_layers, targets, config,
                                                              group_detr, access.get(), samples);
  auto matcher_indices_all =
      access.get().pack(cpu_indices, targets.offsets, outputs.main.pred_logits.device());
  const auto layer_samples = [&](size_t i) -> const LayerMaskSamples& {
    static const LayerMaskSamples random_samples;
    return samples.empty() ? random_samples : samples[i];
  };
  auto calculate_layer = [&, index = std::size_t{0}](CriterionTensors& terms) mutable {
    const auto& output = *matcher_layers[index];
    const bool main_output = index == 0;
    const auto& indices = matcher_indices_all[index];
    auto* layer_statistics = main_output ? statistics : nullptr;
    loss_labels(terms, output, targets, indices, config, num_boxes_value, main_output,
                layer_statistics);
    loss_cardinality(terms, output, targets, layer_statistics);
    loss_boxes(terms, output, targets, indices, num_boxes_value);
    if (!config.keypoints_per_class.empty())
      loss_keypoints(terms, output, targets, indices, config, num_boxes_value);
    if (config.include_masks)
      loss_masks(terms, output, targets, indices, config, num_boxes_value, layer_samples(index),
                 index, observation ? &observation->at(index) : nullptr);
    ++index;
  };
  CriterionResult losses;
  calculate_layer(losses.main);
  losses.auxiliary.resize(outputs.aux_outputs.size());
  if (!losses.auxiliary.empty()) {
    mmltk::common::logging::ScopedProfile profile_rfdetr_criterion_aux{"rfdetr.criterion.aux"};
    for (auto& terms : losses.auxiliary)
      calculate_layer(terms);
  }
  if (outputs.enc_outputs.has_value()) {
    mmltk::common::logging::ScopedProfile profile_rfdetr_criterion_encoder{
      "rfdetr.criterion.encoder"};
    calculate_layer(losses.encoder.emplace());
  }
  return losses;
}

torch::Tensor weighted_detection_loss(const CriterionResult& losses, const DetectionConfig& config,
                                      const torch::Device& device,
                                      torch::Tensor* auxiliary_weighted) {
  mmltk::common::logging::ScopedProfile profile_rfdetr_criterion_weighted_total{
    "rfdetr.criterion.weighted_total"};
  auto total = torch::zeros({}, torch::TensorOptions().dtype(torch::kFloat32).device(device));
  bool has_loss = false;
  for (const auto& item : config.weights) {
    const auto* found = losses.find(item.key);
    if (!found)
      continue;
    auto weighted = *found * item.coefficient;
    if (auxiliary_weighted && item.key.layer.kind() != CriterionLayer::Kind::Main)
      *auxiliary_weighted =
          auxiliary_weighted->defined() ? *auxiliary_weighted + weighted : weighted;
    if (!has_loss) {
      total = weighted;
      has_loss = true;
    } else {
      total = total + weighted;
    }
  }
  if (!has_loss) {
    throw std::runtime_error("native RF-DETR criterion returned no weighted losses");
  }
  return total;
}
}  // namespace mmltk::backend::models::rfdetr
