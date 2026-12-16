#include <ATen/Context.h>
#include <c10/core/TensorImpl.h>
#include <ATen/CPUGeneratorImpl.h>
#include <cuda_runtime_api.h>
#include <ATen/TensorIndexing.h>
#include <torch/nn/functional.h>
#include <torch/torch.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <fstream>
#include <limits>
#include <memory>
#include <meta>
#include <type_traits>
#include <span>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_set>
#include <unordered_map>
#include <utility>
#include <vector>
#include "model.h"
#include "detail/export_trace.h"
#include "detail/synchronized_batch_norm.h"
#include "detail/class_tensor_axes.h"
#include "detail/backbone.h"
#include "detail/keypoint_head.h"
#include "keypoint_layout.h"
#include "detail/decoder_attention.h"
#include "detail/selective_compilation.h"
#include "detail/tensor_trace.h"
#include "detail/modules_technical.h"
#include "detail/linear.h"
#include "src/backend/ml/cuda/torch_cuda_utils.h"
#include "src/frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include "detail/training_supervision.h"
#include "src/backend/ml/layers/ms_deform_attn.h"
#include "src/backend/models/rfdetr/contract/model_config.h"
#include "src/backend/models/rfdetr/contract/preset_catalog.h"
#include "src/common/math/checked_arithmetic.h"
import mmltk.backend.ml.cuda.gpu_quiescence;
import mmltk.common.logging.mmltk_logging;
import mmltk.common.logging.profile_utils;
namespace F = torch::nn::functional;
namespace mmltk::backend::models::rfdetr {
using mmltk::backend::ml::layers::ms_deform_attn_cuda_autograd;
using mmltk::backend::ml::layers::ms_deform_attn_reference;
struct NativeRfDetrModel::Impl final : torch::nn::Module {
 explicit Impl(const NativeRfDetrConfig& config, ModelClassLayout layout);
 std::shared_ptr<const ResolvedClassLayout> layout_;
 struct ImmutableWeights final {
  torch::OrderedDict<std::string, torch::Tensor> parameters;
  torch::OrderedDict<std::string, torch::Tensor> buffers;
  // Only populated while a mutable source is being copied. Failed physical
  // settlement retains the original allocations alongside partial destinations.
  std::vector<torch::Tensor> copying_sources;
 };
 std::shared_ptr<const ImmutableWeights> immutable_weights_;
 bool force_pytorch_deformable_attn_ = false;
 bool force_math_attention_ = false;
 void require_mutable() const {
  if (immutable_weights_) throw std::logic_error("immutable inference weights cannot be mutated");
 }
 ModelOutputs forward_for_match_free(const NestedTensor& batch);
 void initialize_training_supervision(std::uint64_t request_seed);
 TrainingLoss supervision_loss(const ModelOutputs& outputs, const PreparedTargets& targets, const DeviceLossNormalizer& normalizer, bool training_mode);
 void configure_supervision_timing(const SupervisionTimingSetup& setup);
 void begin_supervised_step_timing();
 void end_supervised_step_timing();
 void begin_criterion_timing();
 void end_criterion_timing();
 SupervisionTimingHandoff harvest_supervision_timing();
 ModelStateLoadSummary load_normalized_state(const std::vector<NormalizedModelStateEntry>& state, bool strict = false, const ModelClassLayout* admitted_layout = nullptr);
 detail::NormalizedModelStateCandidate stage_normalized_state(const std::vector<NormalizedModelStateEntry>& state, detail::NormalizedModelStateAdmission admission,
  const ResolvedClassLayout* source_layout = nullptr, std::optional<FreshTransferQueryRetention> query_retention = std::nullopt);
 void commit_normalized_state(detail::NormalizedModelStateCandidate candidate);
 void optimize_for_inference(int batch_size, bool for_training, CompilationMode mode);
 void set_force_pytorch_deformable_attn(bool value);
 [[nodiscard]] const NativeRfDetrConfig& config() const noexcept { return config_; }
 struct TrainingSupervisionRuntimeState {
  TrainingSupervisionConfig config;
  bool has_owner = false;
  bool initialized = false;
 };
 TrainingSupervisionRuntimeState export_training_supervision_runtime() const;
 void import_training_supervision_runtime(const TrainingSupervisionRuntimeState& state);
 [[nodiscard]] std::vector<detail::ClassTensorAxis> class_axes() const;
 ModelOutputs forward_impl(const NestedTensor& batch, bool include_masks, ModelOutputSelection selection, bool capture_match_free_features, const DenoisingQueryBatch* denoising = nullptr);
 ModelOutputs forward_ordinary(const NestedTensor& batch, bool include_masks, ModelOutputSelection selection, bool capture_match_free_features, const DenoisingQueryBatch* denoising,
  std::vector<torch::Tensor>* encoder_indices = nullptr);
 ModelOutputs forward_with_denoising(const NestedTensor& batch, const PreparedTargets& targets, const TrainingStepIdentity& identity);
 NativeRfDetrConfig config_;
 const KeypointTensorLayout keypoint_layout_;
 torch::nn::ModuleList backbone_{nullptr};
 std::shared_ptr<torch::nn::Module> transformer_;
 torch::nn::Linear class_embed{nullptr};
 std::shared_ptr<torch::nn::Module> bbox_embed_;
 torch::nn::Embedding refpoint_embed{nullptr};
 torch::nn::Embedding query_feat{nullptr};
 std::shared_ptr<torch::nn::Module> segmentation_head_;
 std::shared_ptr<RfDetrMlpImpl> keypoint_embed_;
 torch::Tensor keypoint_active_mask_;
 std::shared_ptr<TrainingSupervisionImpl> training_supervision_;
 detail::TensorTrace full_trace_{"full_model"};
 // Each mode retains the layout of its one admitted TensorTrace signature.
 // Mismatched masks or output selections execute ordinary code without replacing it.
 std::array<ModelOutputs, 2> full_output_layout_;
 detail::SelectiveTensorRegion backbone_region_{"backbone"};
 std::array<CompilationMode, 2> observation_modes_{CompilationMode::kNone, CompilationMode::kNone};
};
namespace {
using namespace torch::indexing;
using detail::kQueryFeatureWeight;
using detail::kReferencePointWeight;
// Backbone features come out at their own spatial resolution, so the padding mask has to be rebound
// to each feature map. Every backbone path does it the same way, so the resize lives here once.
torch::Tensor resize_mask_to_feature(const torch::Tensor& mask, const torch::Tensor& feature) {
 return F::interpolate(mask.unsqueeze(1).to(torch::kFloat32), F::InterpolateFuncOptions().size(std::vector<int64_t>{feature.size(2), feature.size(3)}).mode(torch::kNearest))
  .squeeze(1)
  .to(torch::kBool);
}
// Reparameterized box refinement: scales the delta's center offset by the base extent and applies the delta's
// log-space width/height factor to the base extent. The last dimension is cxcywh;
// leading decoder, batch and query dimensions broadcast normally.
torch::Tensor reparam_box_refine(const torch::Tensor& base, const torch::Tensor& delta) {
 auto cxcy = delta.index({Ellipsis, Slice(None, 2)}) * base.index({Ellipsis, Slice(2, None)}) + base.index({Ellipsis, Slice(None, 2)});
 auto wh = delta.index({Ellipsis, Slice(2, None)}).exp() * base.index({Ellipsis, Slice(2, None)});
 return torch::cat({cxcy, wh}, -1);
}
struct NativeTransformerOutput {
 torch::Tensor hidden_states;
 torch::Tensor refs_unsigmoid;
 torch::Tensor enc_memory;
 torch::Tensor enc_boxes;
 torch::Tensor keypoint_hidden_states;
 torch::Tensor enc_keypoints;
 torch::Tensor enc_logits;
};
torch::Tensor gen_sineembed_for_position(const torch::Tensor& pos_tensor, int64_t dim) {
 const double scale = 2.0 * M_PI;
 auto dim_t = torch::arange(dim, torch::TensorOptions().dtype(pos_tensor.dtype()).device(pos_tensor.device()));
 dim_t = torch::pow(torch::full_like(dim_t, 10000.0), 2.0 * torch::floor(dim_t / 2.0) / static_cast<double>(dim));
 auto encode = [&](const torch::Tensor& embed) {
  auto value = embed.unsqueeze(-1) / dim_t;
  return torch::stack(
   {
    value.slice(-1, 0, c10::nullopt, 2).sin(),
    value.slice(-1, 1, c10::nullopt, 2).cos(),
   },
   -1)
   .flatten(-2);
 };
 std::vector<torch::Tensor> encoded;
 encoded.reserve(pos_tensor.size(-1));
 encoded.push_back(encode(pos_tensor.select(-1, 1) * scale));
 encoded.push_back(encode(pos_tensor.select(-1, 0) * scale));
 if (pos_tensor.size(-1) == 4) {
  encoded.push_back(encode(pos_tensor.select(-1, 2) * scale));
  encoded.push_back(encode(pos_tensor.select(-1, 3) * scale));
 } else if (pos_tensor.size(-1) != 2) {
  throw std::runtime_error("RF-DETR sine embedding expects last dim 2 or 4");
 }
 return torch::cat(encoded, -1);
}
}  // namespace
namespace {
class FeatureLayout {
public:
 FeatureLayout(std::vector<int64_t> shape_values, const torch::Device& device, const c10::ScalarType scalar_type) : shape_values_(std::move(shape_values)), device_(device), scalar_type_(scalar_type) {
  if (shape_values_.empty() || shape_values_.size() % 2U != 0U) { throw std::invalid_argument("RF-DETR feature layout requires height/width pairs"); }
  spatial_shapes_ = torch::tensor(shape_values_, torch::TensorOptions().dtype(torch::kLong).device(torch::kCPU)).view({static_cast<int64_t>(shape_values_.size() / 2U), 2}).contiguous();
  level_start_index_ = torch::cat({spatial_shapes_.new_zeros({1}), spatial_shapes_.prod(1).cumsum(0).slice(0, 0, -1)}).contiguous();
  offset_normalizer_ = torch::stack({spatial_shapes_.select(1, 1), spatial_shapes_.select(1, 0)}, -1).to(device_, scalar_type_, false, true).contiguous();
 }
 bool compatible(const std::vector<int64_t>& shape_values, const torch::Device& device, const c10::ScalarType scalar_type) const {
  return shape_values_ == shape_values && device_ == device && scalar_type_ == scalar_type;
 }
 void require_compatible(const std::vector<int64_t>& shape_values, const torch::Device& device, const c10::ScalarType scalar_type) const {
  if (shape_values_ != shape_values) throw std::invalid_argument("RF-DETR feature layout changed after static construction");
  if (device_ != device || scalar_type_ != scalar_type) throw std::invalid_argument("RF-DETR feature layout has one fixed device projection");
 }
 [[nodiscard]] const torch::Tensor& spatial_shapes() const noexcept { return spatial_shapes_; }
 [[nodiscard]] const torch::Tensor& level_start_index() const noexcept { return level_start_index_; }
 [[nodiscard]] const torch::Tensor& offset_normalizer() const noexcept { return offset_normalizer_; }

private:
 std::vector<int64_t> shape_values_;
 torch::Device device_;
 c10::ScalarType scalar_type_;
 torch::Tensor spatial_shapes_;
 torch::Tensor level_start_index_;
 torch::Tensor offset_normalizer_;
};
class MSDeformAttnImpl : public torch::nn::Module {
public:
 MSDeformAttnImpl(int64_t d_model, int64_t n_levels, int64_t n_heads, int64_t n_points)
     : d_model_(d_model),
       n_levels_(n_levels),
       n_heads_(n_heads),
       n_points_(n_points),
       sampling_offsets(register_module("sampling_offsets", torch::nn::Linear(d_model, n_heads * n_levels * n_points * 2))),
       attention_weights(register_module("attention_weights", torch::nn::Linear(d_model, n_heads * n_levels * n_points))),
       value_proj(register_module("value_proj", torch::nn::Linear(d_model, d_model))),
       output_proj(register_module("output_proj", torch::nn::Linear(d_model, d_model))) {
  if (d_model_ % n_heads_ != 0) { throw std::runtime_error("RF-DETR MSDeformAttn requires d_model divisible by n_heads"); }
  reset_parameters();
 }
 torch::Tensor forward(
  const torch::Tensor& query, const torch::Tensor& reference_points, const torch::Tensor& input_flatten, const FeatureLayout& feature_layout, const torch::Tensor& input_padding_mask) {
  detail::ExportModuleScope origin(*this);
  mmltk::common::logging::ScopedProfile profile_rfdetr_model_ms_deform_attn{"rfdetr.model.ms_deform_attn"};
  const int64_t batch = query.size(0);
  const int64_t len_q = query.size(1);
  const int64_t len_in = input_flatten.size(1);
  auto value = detail::linear_forward(*value_proj, input_flatten);
  if (input_padding_mask.defined()) { value = value.masked_fill(input_padding_mask.unsqueeze(-1), 0.0); }
  auto offsets = detail::linear_forward(*sampling_offsets, query).view({batch, len_q, n_heads_, n_levels_, n_points_, 2});
  auto attention = torch::softmax(detail::linear_forward(*attention_weights, query).view({batch, len_q, n_heads_, n_levels_ * n_points_}), -1).view({batch, len_q, n_heads_, n_levels_, n_points_});
  torch::Tensor sampling_locations;
  if (reference_points.size(-1) == 2) {
   sampling_locations = reference_points.unsqueeze(2).unsqueeze(4) + offsets / feature_layout.offset_normalizer().view({1, 1, 1, n_levels_, 1, 2});
  } else if (reference_points.size(-1) == 4) {
   sampling_locations = reference_points.index({Slice(), Slice(), Slice(), Slice(None, 2)}).unsqueeze(2).unsqueeze(4) +
                        offsets / static_cast<double>(n_points_) * reference_points.index({Slice(), Slice(), Slice(), Slice(2, None)}).unsqueeze(2).unsqueeze(4) * 0.5;
  } else {
   throw std::runtime_error("RF-DETR MSDeformAttn expects reference_points last dim 2 or 4");
  }
  value = value.view({batch, len_in, n_heads_, d_model_ / n_heads_});
  torch::Tensor attended;
  if (value.is_cuda() && !force_pytorch_deformable_attn_) {
   attended = ms_deform_attn_cuda_autograd(value, feature_layout.spatial_shapes(), feature_layout.level_start_index(), sampling_locations, attention, im2col_step_);
  } else {
   attended = ms_deform_attn_reference(value, feature_layout.spatial_shapes(), sampling_locations, attention);
  }
  return detail::linear_forward(*output_proj, attended);
 }
 void reset_parameters() {
  torch::NoGradGuard no_grad;
  sampling_offsets->weight.zero_();
  auto thetas = torch::arange(n_heads_, torch::TensorOptions().dtype(torch::kFloat32)) * (2.0 * M_PI / static_cast<double>(n_heads_));
  auto grid_init = torch::stack({thetas.cos(), thetas.sin()}, -1);
  grid_init = (grid_init / std::get<0>(grid_init.abs().max(-1, true))).view({n_heads_, 1, 1, 2}).repeat({1, n_levels_, n_points_, 1});
  for (int64_t index = 0; index < n_points_; ++index) { grid_init.index_put_({Slice(), Slice(), index, Slice()}, grid_init.index({Slice(), Slice(), index, Slice()}) * (index + 1)); }
  sampling_offsets->bias.copy_(grid_init.view(-1));
  attention_weights->weight.zero_();
  attention_weights->bias.zero_();
  torch::nn::init::xavier_uniform_(value_proj->weight);
  value_proj->bias.zero_();
  torch::nn::init::xavier_uniform_(output_proj->weight);
  output_proj->bias.zero_();
 }

private:
 int64_t d_model_ = 0;
 int64_t n_levels_ = 0;
 int64_t n_heads_ = 0;
 int64_t n_points_ = 0;
 int64_t im2col_step_ = 64;
 torch::nn::Linear sampling_offsets{nullptr};
 torch::nn::Linear attention_weights{nullptr};
 torch::nn::Linear value_proj{nullptr};
 torch::nn::Linear output_proj{nullptr};

public:
 bool force_pytorch_deformable_attn_ = false;
};
TORCH_MODULE(MSDeformAttn);
class NativeDecoderLayerImpl : public torch::nn::Module {
public:
 bool force_math_attention_ = false;
 NativeDecoderLayerImpl(
  int64_t d_model, int64_t sa_nhead, int64_t ca_nhead, int64_t dim_feedforward, int64_t num_feature_levels, int64_t dec_n_points, const NativeRfDetrConfig* keypoint_config = nullptr)
     : self_attn(register_module("self_attn", torch::nn::MultiheadAttention(torch::nn::MultiheadAttentionOptions(d_model, sa_nhead).dropout(0.0)))),
       norm1(register_module("norm1", torch::nn::LayerNorm(std::vector<int64_t>{d_model}))),
       cross_attn(register_module("cross_attn", MSDeformAttn(d_model, num_feature_levels, ca_nhead, dec_n_points))),
       linear1(register_module("linear1", torch::nn::Linear(d_model, dim_feedforward))),
       linear2(register_module("linear2", torch::nn::Linear(dim_feedforward, d_model))),
       norm2(register_module("norm2", torch::nn::LayerNorm(std::vector<int64_t>{d_model}))),
       norm3(register_module("norm3", torch::nn::LayerNorm(std::vector<int64_t>{d_model}))) {
  if (keypoint_config && keypoint_config->has_keypoints()) {
   const auto& config = *keypoint_config;
   const int64_t width = d_model / config.keypoint_dimension_downscale;
   if (config.keypoint_dimension_downscale > 1) {
    inst_in_proj = register_module("inst_in_proj", torch::nn::Linear(d_model, width));
    inst_pos_in_proj = register_module("inst_pos_in_proj", torch::nn::Linear(d_model, width));
    inst_out_proj = register_module("inst_out_proj", torch::nn::Linear(width, d_model));
    memory_in_proj = register_module("memory_in_proj", torch::nn::Linear(d_model, width));
   }
   kp_inst_self_attn =
    register_module("kp_inst_self_attn", torch::nn::MultiheadAttention(torch::nn::MultiheadAttentionOptions(width, std::max<int64_t>(1, sa_nhead / config.keypoint_dimension_downscale)).dropout(0.0)));
   kp_inst_norm = register_module("kp_inst_norm", torch::nn::LayerNorm(std::vector<int64_t>{d_model}));
   kp_norm = register_module("kp_norm", torch::nn::LayerNorm(std::vector<int64_t>{width}));
   if (config.inter_instance_keypoint_attention) {
    inter_inst_kp_attn = register_module(
     "inter_inst_kp_attn", torch::nn::MultiheadAttention(torch::nn::MultiheadAttentionOptions(width, std::max<int64_t>(1, ca_nhead / config.keypoint_dimension_downscale)).dropout(0.0)));
    inter_inst_kp_norm = register_module("inter_inst_kp_norm", torch::nn::LayerNorm(std::vector<int64_t>{width}));
   }
   if (config.keypoint_cross_attention) {
    kp_cross_attn = register_module("kp_cross_attn", MSDeformAttn(width, num_feature_levels, std::max<int64_t>(1, ca_nhead / config.keypoint_dimension_downscale), dec_n_points));
    kp_cross_attn_norm = register_module("kp_cross_attn_norm", torch::nn::LayerNorm(std::vector<int64_t>{width}));
   }
   kp_linear1 = register_module("kp_linear1", torch::nn::Linear(width, width * 4));
   kp_linear3 = register_module("kp_linear3", torch::nn::Linear(width * 4, width));
   kp_norm5 = register_module("kp_norm5", torch::nn::LayerNorm(std::vector<int64_t>{width}));
   instance_kp_layer_scale = register_parameter("instance_kp_layer_scale", torch::ones({1}) * 1.e-6);
  }
 }
 torch::Tensor forward(const torch::Tensor& tgt, const torch::Tensor& memory, const torch::Tensor& memory_key_padding_mask, const torch::Tensor& query_pos, const torch::Tensor& reference_points,
  const FeatureLayout& feature_layout, const DecoderQueryLayout& query_layout, torch::Tensor* keypoints = nullptr, const torch::Tensor& keypoint_position = {}, const torch::Tensor& keypoint_mask = {},
  const torch::Tensor& keypoint_memory = {}) {
  detail::ExportModuleScope origin(*this);
  const auto attended = isolated_group_self_attention(self_attn, tgt, query_pos, query_layout, force_math_attention_);
  auto output = norm1->forward(tgt + attended);
  auto cross = cross_attn->forward(positioned_attention_input(output, query_pos, is_training()), reference_points, memory, feature_layout, memory_key_padding_mask);
  output = post_cross_attention(output, cross);
  if (keypoints) {
   auto& joints = *keypoints;
   const auto batch = joints.size(0), queries = joints.size(1), count = joints.size(2), width = joints.size(3);
   const auto project = [](const torch::nn::Linear& projection, const torch::Tensor& input) { return projection ? detail::linear_forward(*projection, input) : input; };
   const auto instance = project(inst_in_proj, output), position = project(inst_pos_in_proj, query_pos);
   auto combined = torch::cat({instance.unsqueeze(2), joints}, 2).reshape({batch * queries, count + 1, width});
   auto positions = torch::cat({torch::zeros_like(instance).unsqueeze(2), keypoint_position}, 2).reshape({batch * queries, count + 1, width});
   auto attended_keypoints = keypoint_self_attention(kp_inst_self_attn, combined, positions, keypoint_mask, force_math_attention_).reshape({batch, queries, count + 1, width});
   output = kp_inst_norm->forward(output + project(inst_out_proj, attended_keypoints.select(2, 0)) * instance_kp_layer_scale);
   joints = kp_norm->forward(joints + attended_keypoints.narrow(2, 1, count));
   if (inter_inst_kp_attn) {
    auto swapped = joints.transpose(1, 2).reshape({batch * count, queries, width});
    auto swapped_position = position.unsqueeze(1).expand({batch, count, queries, width}).reshape({batch * count, queries, width});
    auto cross_instance = keypoint_self_attention(inter_inst_kp_attn, swapped, swapped_position, {}, force_math_attention_).reshape({batch, count, queries, width}).transpose(1, 2);
    joints = inter_inst_kp_norm->forward(joints + cross_instance);
   }
   if (kp_cross_attn) {
    auto query = (joints + position.unsqueeze(2)).reshape({batch, queries * count, width});
    auto references = reference_points.unsqueeze(2)
                       .expand({batch, queries, count, reference_points.size(2), reference_points.size(3)})
                       .reshape({batch, queries * count, reference_points.size(2), reference_points.size(3)});
    auto attended_joints = kp_cross_attn->forward(query, references, project(memory_in_proj, keypoint_memory.defined() ? keypoint_memory : memory), feature_layout, memory_key_padding_mask);
    joints = kp_cross_attn_norm->forward(joints + attended_joints.reshape({batch, queries, count, width}));
   }
   joints = kp_norm5->forward(joints + detail::linear_forward(*kp_linear3, torch::relu(detail::linear_forward(*kp_linear1, joints))));
  }
  return output;
 }
 void prepare_selective(bool training, bool enabled, std::int64_t batch_size) { tail_region_.prepare(training, enabled, batch_size); }
 void invalidate_selective() { tail_region_.invalidate(); }

private:
 friend struct test_support::DecoderTailTestAccess;
 torch::Tensor post_cross_attention(const torch::Tensor& residual, const torch::Tensor& cross) {
  return tail_region_
   .invoke(is_training(), {residual, cross}, {norm2.get(), linear1.get(), linear2.get(), norm3.get()},
    [this](const auto& inputs) { return detail::SelectiveTensorRegion::Tensors{ordinary_post_cross_attention(inputs[0], inputs[1])}; })
   .front();
 }
 torch::Tensor ordinary_post_cross_attention(const torch::Tensor& residual, const torch::Tensor& cross) {
  // These RF-DETR dropout probabilities are permanently zero. Calling dropout
  // still records it, and JIT autodiff's native_dropout consumes CUDA RNG at p=0.
  auto output = norm2->forward(residual + cross);
  auto feed_forward = detail::linear_forward(*linear2, detail::linear_relu_forward(*linear1, output));
  return norm3->forward(output + feed_forward);
 }
 torch::nn::Linear inst_in_proj{nullptr}, inst_pos_in_proj{nullptr}, inst_out_proj{nullptr}, memory_in_proj{nullptr}, kp_linear1{nullptr}, kp_linear3{nullptr};
 torch::nn::MultiheadAttention kp_inst_self_attn{nullptr}, inter_inst_kp_attn{nullptr};
 torch::nn::LayerNorm kp_inst_norm{nullptr}, kp_norm{nullptr}, inter_inst_kp_norm{nullptr}, kp_cross_attn_norm{nullptr}, kp_norm5{nullptr};
 MSDeformAttn kp_cross_attn{nullptr};
 torch::Tensor instance_kp_layer_scale;
 detail::SelectiveTensorRegion tail_region_{"decoder_tail", true};
 torch::nn::MultiheadAttention self_attn{nullptr};
 torch::nn::LayerNorm norm1{nullptr};
 MSDeformAttn cross_attn{nullptr};
 torch::nn::Linear linear1{nullptr};
 torch::nn::Linear linear2{nullptr};
 torch::nn::LayerNorm norm2{nullptr};
 torch::nn::LayerNorm norm3{nullptr};
};
TORCH_MODULE(NativeDecoderLayer);
class NativeDecoderImpl : public torch::nn::Module {
public:
 explicit NativeDecoderImpl(const NativeRfDetrConfig& config, const KeypointTensorLayout& keypoints)
     : num_layers_(config.dec_layers),
       d_model_(config.hidden_dim),
       lite_refpoint_refine_(config.lite_refpoint_refine),
       bbox_reparam_(config.bbox_reparam),
       layers(register_module("layers", torch::nn::ModuleList())),
       norm(register_module("norm", torch::nn::LayerNorm(std::vector<int64_t>{config.hidden_dim}))),
       ref_point_head(register_module("ref_point_head", std::make_shared<RfDetrMlpImpl>(2 * config.hidden_dim, config.hidden_dim, config.hidden_dim, 2))) {
  for (int64_t index = 0; index < num_layers_; ++index) {
   layers->push_back(NativeDecoderLayer(config.hidden_dim, config.sa_nheads, config.ca_nheads, config.dim_feedforward, 1, config.dec_n_points, &config));
  }
  // Upstream clones one decoder layer before the transformer Xavier sweep.
  // Rank-two weights will be independently reset; its untouched biases and
  // normalization vectors retain the prototype's values across layers.
  torch::NoGradGuard no_grad;
  if (config.has_keypoints()) {
   keypoint_pos_embed = register_parameter("keypoint_pos_embed", torch::randn({keypoints.compact_count(), config.hidden_dim / config.keypoint_dimension_downscale}));
   keypoint_class_mask = register_buffer("keypoint_class_mask", keypoints.class_mask());
  }
  const auto prototype = num_layers_ > 0 ? layers[0]->named_parameters() : torch::OrderedDict<std::string, torch::Tensor>{};
  for (int64_t index = 1; index < num_layers_; ++index)
   for (auto& parameter : layers[index]->named_parameters())
    if (parameter.value().dim() <= 1) parameter.value().copy_(prototype[parameter.key()]);
 }
 void set_bbox_embed(const std::shared_ptr<RfDetrMlpImpl>& bbox_embed) { bbox_embed_ = bbox_embed; }
 std::pair<torch::Tensor, torch::Tensor> forward(const torch::Tensor& tgt, const torch::Tensor& memory, const torch::Tensor& memory_key_padding_mask, const torch::Tensor& pos,
  const torch::Tensor& refpoints_unsigmoid, const FeatureLayout& feature_layout, const torch::Tensor& valid_ratios, const DecoderQueryLayout& query_layout, torch::Tensor keypoints,
  torch::Tensor& keypoint_states, const torch::Tensor& keypoint_memory, ModelOutputSelection selection) {
  const bool final_only = selection == ModelOutputSelection::Final;
  auto output = tgt;
  std::vector<torch::Tensor> intermediate_keypoints;
  const auto positions = keypoints.defined() ? keypoint_pos_embed.unsqueeze(0).unsqueeze(0).expand_as(keypoints) : torch::Tensor{};
  auto refpoints = refpoints_unsigmoid;
  std::vector<torch::Tensor> intermediate;
  std::vector<torch::Tensor> hs_refpoints_unsigmoid;
  if (!final_only) {
   intermediate.reserve(static_cast<size_t>(num_layers_));
   hs_refpoints_unsigmoid.push_back(refpoints_unsigmoid);
  }
  auto refine = [&](const torch::Tensor& base, const torch::Tensor& delta) {
   if (bbox_reparam_) { return reparam_box_refine(base, delta); }
   return base + delta;
  };
  auto get_reference = [&](const torch::Tensor& ref_input) {
   auto obj_center = ref_input.index({Slice(), Slice(), Slice(None, 4)});
   auto refpoints_input = obj_center.unsqueeze(2) * torch::cat({valid_ratios, valid_ratios}, -1).to(obj_center.dtype()).unsqueeze(1);
   auto query_sine_embed = gen_sineembed_for_position(refpoints_input.index({Slice(), Slice(), 0}), d_model_ / 2);
   auto query_pos = ref_point_head->forward(query_sine_embed);
   return std::make_tuple(refpoints_input, query_pos);
  };
  torch::Tensor refpoints_input;
  torch::Tensor query_pos;
  if (lite_refpoint_refine_) { std::tie(refpoints_input, query_pos) = get_reference(bbox_reparam_ ? refpoints : refpoints.sigmoid()); }
  for (int64_t layer_id = 0; layer_id < num_layers_; ++layer_id) {
   if (!lite_refpoint_refine_) { std::tie(refpoints_input, query_pos) = get_reference(bbox_reparam_ ? refpoints : refpoints.sigmoid()); }
   output = layers[layer_id]->as<NativeDecoderLayer>()->forward(
    output, memory, memory_key_padding_mask, query_pos, refpoints_input, feature_layout, query_layout, keypoints.defined() ? &keypoints : nullptr, positions, keypoint_class_mask, keypoint_memory);
   if (final_only && layer_id + 1 == num_layers_) {
    if (keypoints.defined()) keypoint_states = keypoints.unsqueeze(0);
    return {norm->forward(output).unsqueeze(0), refpoints.unsqueeze(0)};
   }
   if (!final_only && keypoints.defined()) intermediate_keypoints.push_back(keypoints);
   if (!lite_refpoint_refine_ && bbox_embed_) {
    auto new_refpoints = refine(refpoints, bbox_embed_->forward(output));
    if (!final_only && layer_id != num_layers_ - 1) { hs_refpoints_unsigmoid.push_back(new_refpoints); }
    refpoints = new_refpoints.detach();
   }
   if (!final_only) intermediate.push_back(norm->forward(output));
   (void)pos;
  }
  if (!intermediate_keypoints.empty()) keypoint_states = torch::stack(intermediate_keypoints);
  if (bbox_embed_) { return {torch::stack(intermediate), torch::stack(hs_refpoints_unsigmoid)}; }
  return {torch::stack(intermediate), refpoints.unsqueeze(0)};
 }

private:
 torch::Tensor keypoint_pos_embed, keypoint_class_mask;
 int64_t num_layers_ = 0;
 int64_t d_model_ = 0;
 bool lite_refpoint_refine_ = true;
 bool bbox_reparam_ = true;
 torch::nn::ModuleList layers{nullptr};
 torch::nn::LayerNorm norm{nullptr};
 std::shared_ptr<RfDetrMlpImpl> ref_point_head;
 std::shared_ptr<RfDetrMlpImpl> bbox_embed_;
};
std::pair<torch::Tensor, torch::Tensor> gen_encoder_output_proposals(const torch::Tensor& memory, const torch::Tensor& memory_padding_mask, const torch::Tensor& spatial_shapes, bool unsigmoid) {
 const int64_t batch = memory.size(0);
 std::vector<torch::Tensor> proposals;
 proposals.reserve(static_cast<size_t>(spatial_shapes.size(0)));
 int64_t start = 0;
 for (int64_t level = 0; level < spatial_shapes.size(0); ++level) {
  // CLEANUP-IGNORE: Independent attention sampling and proposal generation read the canonical spatial-shape tensor before different tensor algorithms.
  const auto height = spatial_shapes.index({level, 0}).item<int64_t>();
  const auto width = spatial_shapes.index({level, 1}).item<int64_t>();
  torch::Tensor valid_h;
  torch::Tensor valid_w;
  if (memory_padding_mask.defined()) {
   auto mask_flatten = memory_padding_mask.narrow(1, start, height * width).view({batch, height, width, 1});
   valid_h = torch::sum(torch::logical_not(mask_flatten.index({Slice(), Slice(), 0, 0})), 1);
   valid_w = torch::sum(torch::logical_not(mask_flatten.index({Slice(), 0, Slice(), 0})), 1);
  } else {
   valid_h = torch::full({batch}, height, torch::TensorOptions().dtype(torch::kInt64).device(memory.device()));
   valid_w = torch::full({batch}, width, torch::TensorOptions().dtype(torch::kInt64).device(memory.device()));
  }
  auto grid_y = torch::arange(height, torch::TensorOptions().dtype(torch::kFloat32).device(memory.device())).view({height, 1}).repeat({1, width});
  auto grid_x = torch::arange(width, torch::TensorOptions().dtype(torch::kFloat32).device(memory.device())).view({1, width}).repeat({height, 1});
  auto grid = torch::cat({grid_x.unsqueeze(-1), grid_y.unsqueeze(-1)}, -1);
  auto scale = torch::cat({valid_w.unsqueeze(-1), valid_h.unsqueeze(-1)}, 1).view({batch, 1, 1, 2}).to(grid.dtype());
  grid = (grid.unsqueeze(0).expand({batch, -1, -1, -1}) + 0.5) / scale;
  auto wh = torch::ones_like(grid) * (0.05 * std::pow(2.0, static_cast<double>(level)));
  proposals.push_back(torch::cat({grid, wh}, -1).view({batch, -1, 4}));
  start += height * width;
 }
 auto output_proposals = torch::cat(proposals, 1);
 // Tensor::operator& performs the required elementwise conjunction; these
 // expressions are tensors rather than scalar bool operands.
 // cppcheck-suppress bitwiseOnBoolean
 auto output_proposals_valid = ((output_proposals > 0.01) & (output_proposals < 0.99)).all(-1, true);
 if (unsigmoid) {
  output_proposals = torch::log(output_proposals / (1.0 - output_proposals));
  if (memory_padding_mask.defined()) { output_proposals = output_proposals.masked_fill(memory_padding_mask.unsqueeze(-1), std::numeric_limits<float>::infinity()); }
  output_proposals = output_proposals.masked_fill(~output_proposals_valid, std::numeric_limits<float>::infinity());
 } else {
  if (memory_padding_mask.defined()) { output_proposals = output_proposals.masked_fill(memory_padding_mask.unsqueeze(-1), 0.0); }
  output_proposals = output_proposals.masked_fill(~output_proposals_valid, 0.0);
 }
 auto output_memory = memory;
 // CLEANUP-IGNORE: Proposal coordinates and transformer memory are different tensors with distinct masking and output semantics.
 if (memory_padding_mask.defined()) { output_memory = output_memory.masked_fill(memory_padding_mask.unsqueeze(-1), 0.0); }
 output_memory = output_memory.masked_fill(~output_proposals_valid, 0.0);
 return {output_memory.to(memory.dtype()), output_proposals.to(memory.dtype())};
}
class NativeTransformerImpl : public torch::nn::Module {
public:
 [[nodiscard]] std::vector<torch::Tensor> decoder_parameters() const { return decoder->parameters(); }
 explicit NativeTransformerImpl(const NativeRfDetrConfig& config, const KeypointTensorLayout& keypoints)
     : decoder(register_module("decoder", std::make_shared<NativeDecoderImpl>(config, keypoints))),
       enc_output(register_module("enc_output", torch::nn::ModuleList())),
       enc_output_norm(register_module("enc_output_norm", torch::nn::ModuleList())),
       enc_out_class_embed(register_module(std::string(detail::kEncoderClassAxis.module_name()), torch::nn::ModuleList())),
       enc_out_bbox_embed(register_module("enc_out_bbox_embed", torch::nn::ModuleList())),
       config_(config) {
  const int64_t groups = std::max<int64_t>(1, config.group_detr);
  for (int64_t index = 0; index < groups; ++index) {
   enc_output->push_back(torch::nn::Linear(config.hidden_dim, config.hidden_dim));
   enc_output_norm->push_back(torch::nn::LayerNorm(std::vector<int64_t>{config.hidden_dim}));
  }
  if (config.has_keypoints()) {
   const auto total = keypoints.compact_count();
   keypoint_initializer = register_module(
    std::string(detail::kKeypointQueryAxis.module_name()), std::make_shared<detail::ConditionalQueryInitializer>(config.hidden_dim, total, config.hidden_dim / config.keypoint_dimension_downscale));
   keypoint_initializer_enc = register_module(std::string(detail::kEncoderKeypointQueryAxis.module_name()),
    std::make_shared<detail::ConditionalQueryInitializer>(config.hidden_dim, total, config.hidden_dim / config.keypoint_dimension_downscale));
   enc_out_keypoint_embed = register_module("enc_out_keypoint_embed", torch::nn::ModuleList());
  }
  torch::NoGradGuard no_grad;
  // Upstream resets the transformer before the detector installs its group
  // heads. Deformable offsets and uniform attention override the Xavier sweep.
  for (auto& parameter : parameters()) {
   if (parameter.dim() > 1) torch::nn::init::xavier_uniform_(parameter);
  }
  for (const auto& module : modules(false)) {
   if (auto* deformable = dynamic_cast<MSDeformAttnImpl*>(module.get())) deformable->reset_parameters();
  }
 }
 void initialize_detector_heads(const torch::nn::Linear& classifier, const RfDetrMlpImpl& boxes) {
  // Register independent copies only after the ordinary detector's final
  // initialization. Names and parameter storage remain group-local.
  torch::NoGradGuard no_grad;
  const auto class_parameters = classifier->named_parameters();
  const auto box_parameters = boxes.named_parameters();
  for (int64_t index = 0; index < std::max<int64_t>(1, config_.group_detr); ++index) {
   auto class_head = torch::nn::Linear(config_.hidden_dim, std::max(1, config_.num_classes));
   auto box_head = std::make_shared<RfDetrMlpImpl>(config_.hidden_dim, config_.hidden_dim, 4, 3);
   for (auto& parameter : class_head->named_parameters()) parameter.value().copy_(class_parameters[parameter.key()]);
   for (auto& parameter : box_head->named_parameters()) parameter.value().copy_(box_parameters[parameter.key()]);
   enc_out_class_embed->push_back(std::move(class_head));
   enc_out_bbox_embed->push_back(std::move(box_head));
  }
 }
 void initialize_keypoint_heads(const RfDetrMlpImpl& prototype) {
  torch::NoGradGuard guard;
  const auto source = prototype.named_parameters();
  for (int64_t index = 0; index < config_.group_detr; ++index) {
   const auto width = config_.hidden_dim / config_.keypoint_dimension_downscale;
   auto head = std::make_shared<RfDetrMlpImpl>(width, width, KeypointPredictionPacket::size, 3);
   for (auto& parameter : head->named_parameters()) parameter.value().copy_(source[parameter.key()]);
   enc_out_keypoint_embed->push_back(head);
  }
 }
 void set_decoder_bbox_embed(const std::shared_ptr<RfDetrMlpImpl>& bbox_embed) { decoder->set_bbox_embed(bbox_embed); }
 void append_class_axes(std::vector<detail::ClassTensorAxis>& axes) const { detail::kEncoderClassAxis.AppendParameters(axes, *enc_out_class_embed); }
 torch::Tensor encoder_class_logits(const torch::Tensor& hs_enc, bool training_mode) {
  if (!hs_enc.defined()) { return {}; }
  const int64_t groups = training_mode ? std::max<int64_t>(1, config_.group_detr) : 1;
  auto hs_chunks = hs_enc.chunk(groups, 1);
  std::vector<torch::Tensor> logits;
  logits.reserve(static_cast<size_t>(groups));
  for (int64_t index = 0; index < groups; ++index) {
   logits.push_back(detail::linear_forward(enc_out_class_embed->at<torch::nn::LinearImpl>(static_cast<size_t>(index)), hs_chunks[static_cast<size_t>(index)]));
  }
  return torch::cat(logits, 1);
 }
 NativeTransformerOutput forward(const std::vector<torch::Tensor>& srcs, const std::vector<torch::Tensor>& masks, const std::vector<torch::Tensor>& pos_embeds, const torch::Tensor& refpoint_embed,
  const torch::Tensor& query_feat, bool training_mode, const DenoisingQueryBatch* denoising, TrainingSupervisionImpl* supervision, const torch::Tensor& keypoint_features,
  ModelOutputSelection selection, std::vector<torch::Tensor>* encoder_indices = nullptr) {
  mmltk::common::logging::ScopedProfile profile_rfdetr_model_transformer{"rfdetr.model.transformer"};
  if (srcs.empty()) { throw std::runtime_error("RF-DETR transformer requires at least one source feature"); }
  const int64_t batch = srcs.front().size(0);
  std::vector<torch::Tensor> src_flatten;
  std::vector<torch::Tensor> mask_flatten;
  std::vector<torch::Tensor> pos_flatten;
  std::vector<torch::Tensor> valid_ratios;
  std::vector<int64_t> spatial_shape_values;
  src_flatten.reserve(srcs.size());
  mask_flatten.reserve(masks.size());
  pos_flatten.reserve(pos_embeds.size());
  valid_ratios.reserve(masks.size());
  spatial_shape_values.reserve(srcs.size() * 2);
  {
   mmltk::common::logging::ScopedProfile profile_rfdetr_model_transformer_flatten_inputs{"rfdetr.model.transformer.flatten_inputs"};
   for (size_t level = 0; level < srcs.size(); ++level) {
    const auto& src = srcs[level];
    const auto& pos = pos_embeds[level];
    spatial_shape_values.push_back(src.size(2));
    spatial_shape_values.push_back(src.size(3));
    src_flatten.push_back(src.flatten(2).transpose(1, 2));
    pos_flatten.push_back(pos.flatten(2).transpose(1, 2));
    if (!masks.empty()) {
     mask_flatten.push_back(masks[level].flatten(1));
     auto valid_h = torch::sum(torch::logical_not(masks[level].index({Slice(), Slice(), 0})), 1).to(torch::kFloat32) / static_cast<double>(masks[level].size(1));
     auto valid_w = torch::sum(torch::logical_not(masks[level].index({Slice(), 0, Slice()})), 1).to(torch::kFloat32) / static_cast<double>(masks[level].size(2));
     valid_ratios.push_back(torch::stack({valid_w, valid_h}, -1));
    }
   }
  }
  auto memory = torch::cat(src_flatten, 1);
  auto lvl_pos_embed_flatten = torch::cat(pos_flatten, 1);
  torch::Tensor mask_flatten_tensor;
  torch::Tensor valid_ratios_tensor;
  if (!mask_flatten.empty()) {
   mask_flatten_tensor = torch::cat(mask_flatten, 1);
   valid_ratios_tensor = torch::stack(valid_ratios, 1);
  }
  const auto layout_owner = feature_layout(spatial_shape_values, memory.device(), memory.scalar_type());
  const auto& layout = *layout_owner;
  torch::Tensor hidden_states;
  torch::Tensor refs_unsigmoid;
  torch::Tensor enc_memory;
  torch::Tensor enc_boxes;
  torch::Tensor enc_logits;
  torch::Tensor decoder_refpoints;
  torch::Tensor keypoint_hidden_states, enc_keypoints;
  const auto keypoint_memory = keypoint_features.defined() ? keypoint_features.flatten(2).transpose(1, 2) : torch::Tensor{};
  const bool emit_encoder = selection == ModelOutputSelection::Full || config_.dec_layers == 0;
  if (config_.two_stage) {
   mmltk::common::logging::ScopedProfile profile_rfdetr_model_transformer_two_stage{"rfdetr.model.transformer.two_stage"};
   auto [output_memory, output_proposals] = gen_encoder_output_proposals(memory, mask_flatten_tensor, layout.spatial_shapes(), !config_.bbox_reparam);
   const int64_t groups = training_mode ? std::max<int64_t>(1, config_.group_detr) : 1;
   torch::Tensor topk_refs;
   if (groups > 1) {
    const auto expanded_memory = output_memory.unsqueeze(0).expand({groups, -1, -1, -1});
    auto all_memory = detail::grouped_linear_forward(expanded_memory, groups, [&](std::size_t group) -> const torch::nn::LinearImpl& { return enc_output->at<torch::nn::LinearImpl>(group); });
    std::vector<torch::Tensor> norm_weights, norm_biases;
    std::vector<const RfDetrMlpImpl*> box_heads;
    norm_weights.reserve(groups);
    norm_biases.reserve(groups);
    box_heads.reserve(groups);
    for (int64_t group = 0; group < groups; ++group) {
     const auto& norm = enc_output_norm->at<torch::nn::LayerNormImpl>(group);
     norm_weights.push_back(norm.weight);
     norm_biases.push_back(norm.bias);
     box_heads.push_back(&enc_out_bbox_embed->at<RfDetrMlpImpl>(group));
    }
    const auto normalized = F::layer_norm(all_memory, F::LayerNormFuncOptions({config_.hidden_dim}).eps(enc_output_norm->at<torch::nn::LayerNormImpl>(0).options.eps()));
    all_memory = normalized * torch::stack(norm_weights).view({groups, 1, 1, config_.hidden_dim}) + torch::stack(norm_biases).view({groups, 1, 1, config_.hidden_dim});
    const auto all_logits =
     detail::grouped_linear_forward(all_memory, groups, [&](std::size_t group) -> const torch::nn::LinearImpl& { return enc_out_class_embed->at<torch::nn::LinearImpl>(group); });
    const int64_t topk = std::min<int64_t>(config_.num_queries, output_memory.size(1));
    const auto topk_indices = std::get<1>(std::get<0>(all_logits.max(-1)).topk(topk, -1));
    if (encoder_indices) *encoder_indices = topk_indices.unbind(0);
    const auto selected_memory = all_memory.gather(2, topk_indices.unsqueeze(-1).expand({groups, batch, topk, config_.hidden_dim}));
    const auto selected_proposals = output_proposals.unsqueeze(0).expand({groups, -1, -1, -1}).gather(2, topk_indices.unsqueeze(-1).expand({groups, batch, topk, 4}));
    const auto coord_delta = RfDetrMlpImpl::grouped_forward(selected_memory, box_heads);
    const auto gathered_boxes = config_.bbox_reparam ? reparam_box_refine(selected_proposals, coord_delta) : coord_delta + selected_proposals;
    const auto merge_groups = [&](const torch::Tensor& value) { return value.permute({1, 0, 2, 3}).reshape({batch, groups * topk, value.size(-1)}); };
    enc_memory = merge_groups(selected_memory);
    const auto boxes = merge_groups(gathered_boxes);
    if (emit_encoder) enc_boxes = config_.bbox_reparam ? boxes : boxes.sigmoid();
    topk_refs = merge_groups(gathered_boxes.detach());
    enc_logits = merge_groups(all_logits.gather(2, topk_indices.unsqueeze(-1).expand({groups, batch, topk, all_logits.size(-1)})));
   } else {
    const auto output_memory_prenorm = detail::linear_forward(enc_output->at<torch::nn::LinearImpl>(0), output_memory);
    auto output_memory_group = enc_output_norm->at<torch::nn::LayerNormImpl>(0).forward(output_memory_prenorm);
    const auto enc_outputs_class = detail::linear_forward(enc_out_class_embed->at<torch::nn::LinearImpl>(0), output_memory_group);
    const int64_t topk = std::min<int64_t>(config_.num_queries, enc_outputs_class.size(1));
    const auto topk_indices = std::get<1>(std::get<0>(enc_outputs_class.max(-1)).topk(topk, 1));
    if (encoder_indices) encoder_indices->push_back(topk_indices);
    // Upstream normalizes only the gathered rows for the differentiable
    // proposal path. Gathering the full norm's output preserves values but
    // changes its backward reduction and AMP rounding.
    enc_memory = enc_output_norm->at<torch::nn::LayerNormImpl>(0).forward(output_memory_prenorm.gather(1, topk_indices.unsqueeze(-1).expand({batch, topk, config_.hidden_dim})));
    const auto selected_proposals = output_proposals.gather(1, topk_indices.unsqueeze(-1).expand({batch, topk, 4}));
    const auto coord_delta = enc_out_bbox_embed->at<RfDetrMlpImpl>(0).forward(enc_memory);
    const auto boxes = config_.bbox_reparam ? reparam_box_refine(selected_proposals, coord_delta) : coord_delta + selected_proposals;
    topk_refs = boxes.detach();
    if (emit_encoder) enc_boxes = config_.bbox_reparam ? boxes : boxes.sigmoid();
   }
   if (config_.dec_layers > 0) {
    decoder_refpoints = refpoint_embed.unsqueeze(0).repeat({batch, 1, 1});
    const int64_t ts_len = topk_refs.size(1);
    auto refpoints_ts_subset = decoder_refpoints.narrow(1, 0, ts_len);
    auto refpoints_subset = decoder_refpoints.narrow(1, ts_len, decoder_refpoints.size(1) - ts_len);
    if (config_.bbox_reparam) {
     refpoints_ts_subset = reparam_box_refine(topk_refs, refpoints_ts_subset);
    } else {
     refpoints_ts_subset = refpoints_ts_subset + topk_refs;
    }
    decoder_refpoints = torch::cat({refpoints_ts_subset, refpoints_subset}, 1);
   }
  } else if (config_.dec_layers > 0) {
   decoder_refpoints = refpoint_embed.unsqueeze(0).repeat({batch, 1, 1});
  }
  if (emit_encoder && keypoint_initializer_enc) {
   const auto queries = keypoint_initializer_enc->forward(enc_memory);
   const int64_t groups = training_mode ? config_.group_detr : 1;
   const auto query_groups = queries.chunk(groups, 1), box_groups = enc_boxes.chunk(groups, 1);
   std::vector<torch::Tensor> predictions;
   for (int64_t group = 0; group < groups; ++group) predictions.push_back(refine_keypoints(enc_out_keypoint_embed->at<RfDetrMlpImpl>(group).forward(query_groups[group]), box_groups[group]));
   enc_keypoints = torch::cat(predictions, 1);
  }
  if (config_.dec_layers > 0) {
   mmltk::common::logging::ScopedProfile profile_rfdetr_model_transformer_decoder{"rfdetr.model.transformer.decoder"};
   auto tgt = query_feat.unsqueeze(0).repeat({batch, 1, 1});
   DecoderQueryLayout query_layout;
   query_layout.ordinary = {training_mode ? std::max<int64_t>(1, config_.group_detr) : 1, config_.num_queries};
   if (denoising != nullptr) {
    if (!training_mode || denoising->content.size(0) != batch || denoising->layout.ordinary.groups != query_layout.ordinary.groups ||
        denoising->layout.ordinary.queries_per_group != query_layout.ordinary.queries_per_group) {
     throw std::runtime_error("DN queries require the matching training decoder layout");
    }
    query_layout = denoising->layout;
    tgt = torch::cat({tgt, denoising->content.to(tgt.dtype())}, 1);
    const auto dn_references = config_.bbox_reparam ? denoising->normalized_references.to(decoder_refpoints.dtype()) : inverse_sigmoid(denoising->normalized_references).to(decoder_refpoints.dtype());
    decoder_refpoints = torch::cat({decoder_refpoints, dn_references}, 1);
   }
   if (denoising != nullptr) { supervision->begin_denoising_decoder_timing(); }
   try {
    std::tie(hidden_states, refs_unsigmoid) = decoder->forward(tgt, memory, mask_flatten_tensor, lvl_pos_embed_flatten, decoder_refpoints, layout, valid_ratios_tensor.to(memory.dtype()), query_layout,
     keypoint_initializer ? keypoint_initializer->forward(tgt) : torch::Tensor{}, keypoint_hidden_states, keypoint_memory, selection);
   } catch (...) {
    if (denoising != nullptr) { supervision->end_denoising_decoder_timing(); }
    throw;
   }
   if (denoising != nullptr) { supervision->end_denoising_decoder_timing(); }
  }
  return NativeTransformerOutput{
   std::move(hidden_states),
   std::move(refs_unsigmoid),
   std::move(enc_memory),
   std::move(enc_boxes),
   std::move(keypoint_hidden_states),
   std::move(enc_keypoints),
   std::move(enc_logits),
  };
 }

private:
 [[nodiscard]] std::shared_ptr<const FeatureLayout> feature_layout(const std::vector<int64_t>& spatial_shape_values, const torch::Device& device, const c10::ScalarType scalar_type) {
  std::lock_guard lock(feature_layout_mutex_);
  if (!feature_layout_ || (config_.backbone.kind == BackboneKind::PeCoreTiny && !feature_layout_->compatible(spatial_shape_values, device, scalar_type)))
   feature_layout_ = std::make_shared<const FeatureLayout>(spatial_shape_values, device, scalar_type);
  else
   feature_layout_->require_compatible(spatial_shape_values, device, scalar_type);
  return feature_layout_;
 }
 std::shared_ptr<NativeDecoderImpl> decoder;
 torch::nn::ModuleList enc_output{nullptr};
 torch::nn::ModuleList enc_output_norm{nullptr};
 torch::nn::ModuleList enc_out_class_embed{nullptr};
 torch::nn::ModuleList enc_out_bbox_embed{nullptr};
 torch::nn::ModuleList enc_out_keypoint_embed{nullptr};
 std::shared_ptr<detail::ConditionalQueryInitializer> keypoint_initializer, keypoint_initializer_enc;
 NativeRfDetrConfig config_;
 std::mutex feature_layout_mutex_;
 std::shared_ptr<const FeatureLayout> feature_layout_;
};
}  // namespace
NativeRfDetrModel::Impl::Impl(const NativeRfDetrConfig& config, ModelClassLayout layout)
    : config_(config.num_queries > 0 ? config : native_config_from_preset(model_presets().front())),
      keypoint_layout_(config_.keypoints_per_class),
      backbone_(register_module("backbone", torch::nn::ModuleList())),
      class_embed(register_module(std::string(detail::kDecoderClassAxis.module_name()), torch::nn::Linear(config_.hidden_dim, std::max(1, config_.num_classes)))),
      refpoint_embed(
       register_module(std::string(kReferencePointWeight.substr(0, kReferencePointWeight.find('.'))), torch::nn::Embedding(std::max(1, config_.num_queries * std::max(1, config_.group_detr)), 4))),
      query_feat(register_module(
       std::string(kQueryFeatureWeight.substr(0, kQueryFeatureWeight.find('.'))), torch::nn::Embedding(std::max(1, config_.num_queries * std::max(1, config_.group_detr)), config_.hidden_dim))) {
 if (layout.slots.empty()) layout = unresolved_class_layout(static_cast<std::size_t>(config_.num_classes));
 layout_ = std::make_shared<const ResolvedClassLayout>(std::move(layout));
 if (layout_->output_width() != static_cast<std::size_t>(config_.num_classes)) throw std::invalid_argument("model class layout disagrees with configured output width");
 if (training_supervision_enabled(config_.training_supervision)) layout_->require_execution(true);
 if (config_.has_keypoints()) keypoint_layout_.require_class_layout(*layout_);
 backbone_->push_back(std::make_shared<detail::NativeBackboneImpl>(config_));
 backbone_->push_back(PositionEmbeddingSine(config_.hidden_dim / 2, 10000.0, true, 2.0 * M_PI));
 transformer_ = register_module(std::string(detail::kTransformerModule), std::make_shared<NativeTransformerImpl>(config_, keypoint_layout_));
 bbox_embed_ = register_module("bbox_embed", std::make_shared<RfDetrMlpImpl>(config_.hidden_dim, config_.hidden_dim, 4, 3));
 if (config_.has_masks()) { segmentation_head_ = register_module("segmentation_head", std::make_shared<SegmentationHeadImpl>(config_.hidden_dim, std::max<int64_t>(1, config_.dec_layers))); }
 if (auto transformer = std::dynamic_pointer_cast<NativeTransformerImpl>(transformer_)) {
  if (!config_.lite_refpoint_refine) { transformer->set_decoder_bbox_embed(std::dynamic_pointer_cast<RfDetrMlpImpl>(bbox_embed_)); }
 }
 if (config_.has_keypoints()) {
  const auto width = config_.hidden_dim / config_.keypoint_dimension_downscale;
  keypoint_embed_ = register_module("keypoint_embed", std::make_shared<RfDetrMlpImpl>(width, width, KeypointPredictionPacket::size, 3));
  keypoint_active_mask_ = register_buffer("_kp_active_mask", keypoint_layout_.active_mask());
  torch::NoGradGuard guard;
  for (auto& parameter : keypoint_embed_->named_parameters())
   if (parameter.key().starts_with("layers.2.")) parameter.value().zero_();
  std::dynamic_pointer_cast<NativeTransformerImpl>(transformer_)->initialize_keypoint_heads(*keypoint_embed_);
 }
 torch::NoGradGuard no_grad;
 refpoint_embed->weight.zero_();
 const double prior_prob = 0.01;
 const auto bias_value = static_cast<float>(-std::log((1.0 - prior_prob) / prior_prob));
 class_embed->bias.fill_(bias_value);
 if (auto bbox = std::dynamic_pointer_cast<RfDetrMlpImpl>(bbox_embed_)) {
  auto params = bbox->named_parameters(true);
  if (auto* weight = params.find("layers.2.weight")) { weight->zero_(); }
  if (auto* bias = params.find("layers.2.bias")) { bias->zero_(); }
  std::dynamic_pointer_cast<NativeTransformerImpl>(transformer_)->initialize_detector_heads(class_embed, *bbox);
 }
 if (training_supervision_enabled(config_.training_supervision)) {
  auto generator = at::detail::getDefaultCPUGenerator();
  const auto rng_state = generator.get_state();
  try {
   training_supervision_ = register_module(std::string(detail::kTrainingSupervisionModule), std::make_shared<TrainingSupervisionImpl>(config_, layout_->catalog()->size()));
  } catch (...) {
   generator.set_state(rng_state);
   throw;
  }
  generator.set_state(rng_state);
 }
}
std::vector<detail::ClassTensorAxis> NativeRfDetrModel::Impl::class_axes() const {
 std::vector<detail::ClassTensorAxis> axes;
 detail::kDecoderClassAxis.AppendParameters(axes, *class_embed);
 std::dynamic_pointer_cast<NativeTransformerImpl>(transformer_)->append_class_axes(axes);
 if (training_supervision_) training_supervision_->append_class_axes(axes);
 for (const auto& parameter : named_parameters())
  if (const auto shape = detail::class_tensor_shape(parameter.key()); shape && shape->coordinates == detail::ClassTensorCoordinates::NamedJoints)
   axes.push_back({parameter.key(), shape->dimension, shape->coordinates});
 return axes;
}
std::shared_ptr<torch::nn::Module> test_support::DecoderTailTestAccess::make(int64_t width, int64_t feedforward) { return std::make_shared<NativeDecoderLayerImpl>(width, 2, 2, feedforward, 1, 2); }
torch::Tensor test_support::DecoderTailTestAccess::invoke(torch::nn::Module& module, const torch::Tensor& residual, const torch::Tensor& cross, bool selective) {
 auto& layer = dynamic_cast<NativeDecoderLayerImpl&>(module);
 layer.prepare_selective(layer.is_training(), selective, residual.size(0));
 return layer.post_cross_attention(residual, cross);
}
ModelOutputs NativeRfDetrModel::Impl::forward_for_match_free(const NestedTensor& batch) {
 if (!training_supervision_ || !training_supervision_->match_free_enabled() || !training_supervision_->initialized()) {
  throw std::runtime_error("Match-Free forward requires active initialized supervision");
 }
 return forward_impl(batch, config_.has_masks(), ModelOutputSelection::Full, true);
}
ModelOutputs NativeRfDetrModel::Impl::forward_with_denoising(const NestedTensor& batch, const PreparedTargets& targets, const TrainingStepIdentity& identity) {
 if (!is_training() || !training_supervision_ || !training_supervision_->denoising_enabled() || !training_supervision_->initialized()) {
  throw std::runtime_error("DN forward requires active initialized training supervision");
 }
 if (full_trace_.enabled(true)) { throw std::runtime_error("full-trace RF-DETR cannot consume target-dependent DN queries"); }
 auto denoising = training_supervision_->prepare_denoising(targets, identity, batch.tensors.device(), query_feat->weight.scalar_type());
 return forward_impl(batch, config_.has_masks(), ModelOutputSelection::Full, training_supervision_->match_free_enabled(), denoising ? &*denoising : nullptr);
}
void NativeRfDetrModel::Impl::initialize_training_supervision(const std::uint64_t request_seed) {
 if (training_supervision_) { training_supervision_->initialize(request_seed); }
}
NativeRfDetrModel::Impl::TrainingSupervisionRuntimeState NativeRfDetrModel::Impl::export_training_supervision_runtime() const {
 return {
  config_.training_supervision,
  static_cast<bool>(training_supervision_),
  training_supervision_ && training_supervision_->initialized(),
 };
}
void NativeRfDetrModel::Impl::import_training_supervision_runtime(const TrainingSupervisionRuntimeState& state) {
 if (state.config != config_.training_supervision || state.has_owner != static_cast<bool>(training_supervision_)) {
  throw std::runtime_error("RF-DETR model replicas have incompatible training supervision topology");
 }
 if (!training_supervision_) {
  if (state.initialized) { throw std::runtime_error("inactive RF-DETR supervision replica cannot import active runtime state"); }
  return;
 }
 if (!state.initialized) { throw std::runtime_error("RF-DETR training supervision replica source is not initialized"); }
 // Parameters and buffers are copied by the caller first. This operation
 // installs only the one-shot runtime fact and deliberately draws no RNG.
 training_supervision_->install_replicated_initialized_runtime(state.config);
}
TrainingLoss NativeRfDetrModel::Impl::supervision_loss(const ModelOutputs& outputs, const PreparedTargets& targets, const DeviceLossNormalizer& normalizer, const bool training_mode) {
 if (!training_supervision_) { throw std::runtime_error("RF-DETR supervision loss requires an active supervision owner"); }
 return training_supervision_->loss(outputs, targets, normalizer, training_mode);
}
void NativeRfDetrModel::Impl::configure_supervision_timing(const SupervisionTimingSetup& setup) {
 if (training_supervision_) { training_supervision_->configure_timing(setup); }
}
void NativeRfDetrModel::Impl::begin_supervised_step_timing() {
 if (training_supervision_) training_supervision_->begin_supervised_step_timing();
}
void NativeRfDetrModel::Impl::end_supervised_step_timing() {
 if (training_supervision_) training_supervision_->end_supervised_step_timing();
}
void NativeRfDetrModel::Impl::begin_criterion_timing() {
 if (training_supervision_) training_supervision_->begin_criterion_timing();
}
void NativeRfDetrModel::Impl::end_criterion_timing() {
 if (training_supervision_) training_supervision_->end_criterion_timing();
}
SupervisionTimingHandoff NativeRfDetrModel::Impl::harvest_supervision_timing() { return training_supervision_ ? training_supervision_->harvest_timing() : SupervisionTimingHandoff{}; }
namespace {
// Structural projection of the canonical output records. Optional presence and
// vector lengths belong to the ordinary model; no second tensor inventory or
// string-keyed wire vocabulary is maintained by compilation.
template <class Value, class Visitor>
void visit_output_tensors(Value& value, Visitor&& visitor) {
 if constexpr (std::is_same_v<Value, torch::Tensor>) {
  visitor(value);
 } else if constexpr (requires { value.has_value(); }) {
  if (value) visit_output_tensors(*value, visitor);
 } else if constexpr (requires {
                       value.begin();
                       value.end();
                      }) {
  for (auto& element : value) visit_output_tensors(element, visitor);
 } else if constexpr (std::is_class_v<Value>) {
  template for (constexpr auto member : std::define_static_array(std::meta::nonstatic_data_members_of(^^Value, std::meta::access_context::current()))) {
   visit_output_tensors(value.[:member:], visitor);
  }
 } else {
  static_assert(std::is_arithmetic_v<Value>);
 }
}
}  // namespace
ModelOutputs NativeRfDetrModel::Impl::forward_impl(
 const NestedTensor& batch, bool include_masks, ModelOutputSelection selection, bool capture_match_free_features, const DenoisingQueryBatch* denoising) {
 const bool training = is_training();
 if (training && selection == ModelOutputSelection::Final) throw std::logic_error("final prediction output requires evaluation mode");
 if (!full_trace_.enabled(training)) return forward_ordinary(batch, include_masks, selection, capture_match_free_features, denoising);
 if (capture_match_free_features) throw std::runtime_error("full-trace RF-DETR cannot capture Match-Free query features");
 if (denoising) throw std::runtime_error("full-trace RF-DETR cannot consume target-dependent DN queries");
 // Missing masks remain missing in the signature; the ordinary path supplies
 // its own zeros during recording, so mask-presence changes cannot reuse it.
 detail::SelectiveTensorRegion::Tensors inputs{batch.tensors};
 if (batch.mask.defined()) inputs.push_back(batch.mask);
 std::optional<ModelOutputs> ordinary_outputs;
 std::optional<ModelOutputs> candidate_layout;
 const auto values = full_trace_.invoke(training, {inputs.data(), inputs.size()}, {this}, [&](std::span<const torch::Tensor> arguments) {
  ordinary_outputs = forward_ordinary({arguments.front(), arguments.size() == 2 ? arguments[1] : torch::Tensor{}}, include_masks, selection, false, nullptr);
  candidate_layout = *ordinary_outputs;
  std::vector<c10::IValue> packed;
  visit_output_tensors(*candidate_layout, [&](torch::Tensor& tensor) {
   TORCH_CHECK(tensor.defined(), "full-trace output inventory contains an undefined tensor");
   packed.emplace_back(tensor);
   tensor = torch::Tensor{};
  });
  return c10::IValue(c10::ivalue::Tuple::create(std::move(packed)));
 }, (static_cast<std::uint64_t>(selection) << 1) | static_cast<std::uint64_t>(include_masks));
 if (ordinary_outputs) {
  if (values.recorded && candidate_layout) full_output_layout_[training] = std::move(*candidate_layout);
  return std::move(*ordinary_outputs);
 }
 auto output = full_output_layout_[training];
 const auto& tensors = values.output.toTupleRef().elements();
 std::size_t index = 0;
 visit_output_tensors(output, [&](torch::Tensor& tensor) {
  TORCH_CHECK(index < tensors.size(), "full-trace output inventory is incomplete");
  tensor = tensors[index++].toTensor();
 });
 TORCH_CHECK(index == tensors.size(), "full-trace output inventory has unexpected tensors");
 return output;
}
ModelOutputs NativeRfDetrModel::Impl::forward_ordinary(const NestedTensor& batch, const bool include_masks, ModelOutputSelection selection, const bool capture_match_free_features,
 const DenoisingQueryBatch* denoising, std::vector<torch::Tensor>* encoder_indices) {
 const bool is_train = is_training();
 mmltk::common::logging::ScopedProfile profile_rfdetr_model_forward{"rfdetr.model.forward"};
 if (!batch.tensors.defined()) { throw std::runtime_error("NativeRfDetrModel::forward requires batch.tensors"); }
 NestedTensor samples = batch;
 if (!samples.mask.defined()) {
  samples.mask = torch::zeros({samples.tensors.size(0), samples.tensors.size(2), samples.tensors.size(3)}, torch::TensorOptions().dtype(torch::kBool).device(samples.tensors.device()));
 }
 std::vector<NestedTensor> features;
 torch::Tensor keypoint_features;
 {
  mmltk::common::logging::ScopedProfile profile_rfdetr_model_forward_backbone{"rfdetr.model.forward.backbone"};
  auto& backbone = backbone_->at<detail::NativeBackboneImpl>(0);
  auto projected = backbone_region_.invoke(is_train, {samples.tensors}, {&backbone}, [&](const auto& inputs) { return backbone.forward_features(inputs[0]); });
  const auto& feature = projected.front();
  if (projected.size() == 2) keypoint_features = projected[1];
  features.push_back(NestedTensor{feature, resize_mask_to_feature(samples.mask, feature)});
 }
 std::vector<torch::Tensor> srcs;
 std::vector<torch::Tensor> feature_masks;
 std::vector<torch::Tensor> poss;
 srcs.reserve(features.size());
 feature_masks.reserve(features.size());
 poss.reserve(features.size());
 {
  mmltk::common::logging::ScopedProfile profile_rfdetr_model_forward_position_embeddings{"rfdetr.model.forward.position_embeddings"};
  for (const auto& feature : features) {
   srcs.push_back(feature.tensors);
   feature_masks.push_back(feature.mask);
   auto& positions = backbone_->at<PositionEmbeddingSineImpl>(1);
   poss.push_back(config_.backbone.kind == BackboneKind::PeCoreTiny
                   ? positions.forward_mask(feature.mask)
                   : positions.forward_full_valid(feature.tensors.size(0), feature.tensors.size(2), feature.tensors.size(3), feature.tensors.device()));
  }
 }
 const int64_t active_query_count = is_training() ? config_.num_queries * std::max(1, config_.group_detr) : config_.num_queries;
 const auto ref_weights = refpoint_embed->weight.narrow(0, 0, std::max<int64_t>(1, active_query_count));
 const auto query_weights = query_feat->weight.narrow(0, 0, std::max<int64_t>(1, active_query_count));
 auto transformer = std::dynamic_pointer_cast<NativeTransformerImpl>(transformer_);
 auto bbox = std::dynamic_pointer_cast<RfDetrMlpImpl>(bbox_embed_);
 if (!transformer || !bbox) { throw std::runtime_error("RF-DETR native modules are not initialized"); }
 NativeTransformerOutput transformed;
 {
  mmltk::common::logging::ScopedProfile profile_rfdetr_model_forward_transformer{"rfdetr.model.forward.transformer"};
  transformed = transformer->forward(srcs, feature_masks, poss, ref_weights, query_weights, is_training(), denoising, training_supervision_.get(), keypoint_features, selection, encoder_indices);
 }
 std::vector<torch::Tensor> combined_query_features;
 std::vector<torch::Tensor> decoder_query_features;
 if (transformed.hidden_states.defined()) {
  combined_query_features = transformed.hidden_states.unbind(0);
  const auto& states = combined_query_features;
  decoder_query_features.reserve(states.size());
  for (const auto& state : states) { decoder_query_features.push_back(state.narrow(1, 0, active_query_count)); }
 }
 std::vector<torch::Tensor> dense_masks;
 std::vector<SparsePredMasks> sparse_masks;
 auto* segmentation_head = dynamic_cast<SegmentationHeadImpl*>(segmentation_head_.get());
 if (include_masks && segmentation_head_ && !decoder_query_features.empty()) {
  mmltk::common::logging::ScopedProfile profile_rfdetr_model_forward_segmentation{"rfdetr.model.forward.segmentation"};
  if (!segmentation_head) { throw std::runtime_error("RF-DETR segmentation head is not initialized"); }
  if (is_training() || capture_match_free_features) {
   sparse_masks = segmentation_head->sparse_forward(features.front().tensors, combined_query_features, {samples.tensors.size(2), samples.tensors.size(3)});
  } else {
   dense_masks = segmentation_head->forward(features.front().tensors, decoder_query_features, {samples.tensors.size(2), samples.tensors.size(3)}, false, selection);
  }
 }
 ModelOutputs outputs;
 if (denoising != nullptr) {
  DenoisingOutputs dn_outputs;
  dn_outputs.original_labels = denoising->original_labels;
  dn_outputs.original_boxes = denoising->original_boxes;
  dn_outputs.valid_slots = denoising->valid_slots;
  dn_outputs.target_indices = denoising->target_indices;
  dn_outputs.mask_sampling_seed = denoising->mask_sampling_seed;
  dn_outputs.groups = denoising->layout.denoising_groups;
  dn_outputs.queries_per_group = denoising->layout.denoising_queries_per_group;
  outputs.denoising = std::move(dn_outputs);
 }
 if (!decoder_query_features.empty()) {
  mmltk::common::logging::ScopedProfile profile_rfdetr_model_forward_decoder_heads{"rfdetr.model.forward.decoder_heads"};
  // Upstream projects the complete decoder-layer axis in one operation.
  // Separate calls round shared AMP parameter gradients before summing them.
  const auto deltas = bbox->forward(transformed.hidden_states);
  const auto boxes = config_.bbox_reparam ? reparam_box_refine(transformed.refs_unsigmoid, deltas) : (deltas + transformed.refs_unsigmoid).sigmoid();
  auto logits = detail::linear_forward(*class_embed, transformed.hidden_states);
  torch::Tensor joints;
  if (keypoint_embed_) {
   joints = keypoint_layout_.pad(refine_keypoints(keypoint_embed_->forward(transformed.keypoint_hidden_states), transformed.refs_unsigmoid));
   logits = logits + keypoint_layout_.class_logits(joints, keypoint_active_mask_, config_.num_classes);
  }
  for (size_t index = 0; index < decoder_query_features.size(); ++index) {
   const auto& hs = decoder_query_features[index];
   const auto all_boxes = boxes.index({static_cast<int64_t>(index)});
   const auto all_logits = logits.index({static_cast<int64_t>(index)});
   OutputLayer layer;
   layer.pred_logits = all_logits.narrow(1, 0, active_query_count);
   layer.pred_boxes = all_boxes.narrow(1, 0, active_query_count);
   if (joints.defined()) layer.pred_keypoints = joints[static_cast<int64_t>(index)];
   const bool final_decoder_layer = index + 1 == decoder_query_features.size();
   if (capture_match_free_features && (final_decoder_layer || config_.aux_loss)) {
    const int64_t groups = is_training() ? std::max<int64_t>(1, config_.group_detr) : 1;
    const int64_t queries_per_group = hs.size(1) / groups;
    layer.query_features = hs.view({hs.size(0), groups, queries_per_group, hs.size(2)});
    layer.query_layout = SupervisedQueryLayout{groups, queries_per_group};
   }
   if (include_masks && segmentation_head_) {
    if (is_training() || capture_match_free_features) {
     const auto& masks = sparse_masks[index];
     layer.sparse_pred_masks = SparsePredMasks{masks.spatial_features, masks.query_features.narrow(1, 0, active_query_count), masks.bias};
    } else {
     layer.pred_masks = dense_masks[index];
    }
   }
   if (final_decoder_layer) {
    outputs.main = std::move(layer);
   } else if (config_.aux_loss) {
    outputs.aux_outputs.push_back(std::move(layer));
   }
   if (outputs.denoising) {
    DenoisingOutputLayer dn_layer;
    dn_layer.pred_logits = all_logits.narrow(1, active_query_count, denoising->layout.denoising_queries())
                            .view({hs.size(0), denoising->layout.denoising_groups, denoising->layout.denoising_queries_per_group, config_.num_classes});
    dn_layer.pred_boxes =
     all_boxes.narrow(1, active_query_count, denoising->layout.denoising_queries()).view({hs.size(0), denoising->layout.denoising_groups, denoising->layout.denoising_queries_per_group, 4});
    if (include_masks && segmentation_head_) {
     const auto& masks = sparse_masks[index];
     dn_layer.sparse_pred_masks =
      SparsePredMasks{masks.spatial_features, masks.query_features.narrow(1, denoising->layout.ordinary.total_queries(), denoising->layout.denoising_queries()), masks.bias};
    }
    if (final_decoder_layer) {
     outputs.denoising->main = std::move(dn_layer);
    } else {
     outputs.denoising->aux_outputs.push_back(std::move(dn_layer));
    }
   }
  }
 }
 if (config_.two_stage && transformed.enc_memory.defined() && transformed.enc_boxes.defined()) {
  mmltk::common::logging::ScopedProfile profile_rfdetr_model_forward_encoder_heads{"rfdetr.model.forward.encoder_heads"};
  OutputLayer enc_output;
  enc_output.pred_logits = transformed.enc_logits.defined() ? transformed.enc_logits : transformer->encoder_class_logits(transformed.enc_memory, is_training());
  enc_output.pred_boxes = transformed.enc_boxes;
  if (keypoint_embed_) {
   enc_output.pred_keypoints = keypoint_layout_.pad(transformed.enc_keypoints);
   enc_output.pred_logits = enc_output.pred_logits + keypoint_layout_.class_logits(*enc_output.pred_keypoints, keypoint_active_mask_, config_.num_classes);
  }
  if (capture_match_free_features && config_.aux_loss) {
   const int64_t groups = is_training() ? std::max<int64_t>(1, config_.group_detr) : 1;
   const int64_t queries_per_group = transformed.enc_memory.size(1) / groups;
   enc_output.query_features = transformed.enc_memory.view({transformed.enc_memory.size(0), groups, queries_per_group, transformed.enc_memory.size(2)});
   enc_output.query_layout = SupervisedQueryLayout{groups, queries_per_group};
  }
  if (include_masks && segmentation_head_) {
   if (!segmentation_head) { throw std::runtime_error("RF-DETR segmentation head is not initialized"); }
   if (is_training() || capture_match_free_features) {
    enc_output.sparse_pred_masks = segmentation_head->sparse_forward(features.front().tensors, {transformed.enc_memory}, {samples.tensors.size(2), samples.tensors.size(3)}, true)[0];
   } else {
    enc_output.pred_masks = segmentation_head->forward(features.front().tensors, {transformed.enc_memory}, {samples.tensors.size(2), samples.tensors.size(3)}, true)[0];
   }
  }
  if (config_.dec_layers == 0)
   outputs.main = std::move(enc_output);
  else
   outputs.enc_outputs = std::move(enc_output);
 }
 return outputs;
}
ModelStateLoadSummary NativeRfDetrModel::Impl::load_normalized_state(const std::vector<NormalizedModelStateEntry>& state, const bool strict, const ModelClassLayout* admitted_layout) {
 auto next_layout = admitted_layout ? std::make_shared<const ResolvedClassLayout>(*admitted_layout) : layout_;
 if (next_layout->output_width() != static_cast<std::size_t>(config_.num_classes)) throw std::invalid_argument("checkpoint layout disagrees with model output width");
 if (training_supervision_ && next_layout->record() != layout_->record()) throw std::invalid_argument("active supervision checkpoint requires the exact admitted layout");
 if (config_.has_keypoints()) {
  keypoint_layout_.require_class_layout(*next_layout);
  if (layout_->semantic() && (next_layout->record().foreground != layout_->record().foreground || next_layout->record().slots != layout_->record().slots ||
                              next_layout->record().scores != layout_->record().scores || next_layout->record().no_object != layout_->record().no_object))
   throw std::invalid_argument("exact keypoint loading requires the admitted class and joint schema");
 }
 auto candidate = stage_normalized_state(state, strict ? detail::NormalizedModelStateAdmission::Exact : detail::NormalizedModelStateAdmission::PartialExact);
 auto summary = candidate.summary;
 commit_normalized_state(std::move(candidate));
 layout_ = std::move(next_layout);
 return summary;
}
detail::NormalizedModelStateCandidate NativeRfDetrModel::Impl::stage_normalized_state(const std::vector<NormalizedModelStateEntry>& state, const detail::NormalizedModelStateAdmission admission,
 const ResolvedClassLayout* source_layout, const std::optional<FreshTransferQueryRetention> query_retention) {
 if (query_retention && admission != detail::NormalizedModelStateAdmission::FreshTransfer) throw std::invalid_argument("query retention requires fresh transfer admission");
 auto parameters = named_parameters(true);
 auto buffers = named_buffers(true);
 const bool transfer = admission == detail::NormalizedModelStateAdmission::FreshTransfer || admission == detail::NormalizedModelStateAdmission::PartialFreshTransfer;
 const bool partial = admission == detail::NormalizedModelStateAdmission::PartialFreshTransfer || admission == detail::NormalizedModelStateAdmission::PartialExact;
 if (transfer && !source_layout) throw std::invalid_argument("fresh transfer requires the admitted source layout");
 if (transfer) layout_->require_execution(true);
 bool retain_queries = false;
 if (query_retention && query_retention->source_layout.queries_per_group > 0 && query_retention->source_layout.queries_per_group != config_.num_queries) {
  const auto query = std::ranges::find(state, kQueryFeatureWeight, &NormalizedModelStateEntry::name);
  const bool changed_query_rows =
   query != state.end() && query->tensor.defined() && query->tensor.dim() == 2 && query_feat->weight.defined() && query_feat->weight.dim() == 2 && query->tensor.size(0) != query_feat->weight.size(0);
  if (query_retention->explicit_source_count || changed_query_rows) {
   const auto& source = query_retention->source_layout;
   if (source.groups <= 0 || config_.group_detr <= 0 || config_.num_queries <= 0 || source.groups != config_.group_detr)
    throw std::invalid_argument("query-count transfer requires an admitted source group topology");
   const auto checked_rows = [](const SupervisedQueryLayout& layout) {
    return mmltk::common::math::checked_cast<int64_t>(
     mmltk::common::math::checked_multiply(static_cast<std::uint64_t>(layout.queries_per_group), static_cast<std::uint64_t>(layout.groups), "query extent overflows"),
     "query extent exceeds tensor indexing");
   };
   const auto source_rows = checked_rows(source);
   const auto destination_rows = checked_rows({config_.group_detr, config_.num_queries});
   for (const auto& [name, destination] : {std::pair{kQueryFeatureWeight, query_feat->weight}, std::pair{kReferencePointWeight, refpoint_embed->weight}}) {
    const auto entry = std::ranges::find(state, name, &NormalizedModelStateEntry::name);
    if (!destination.defined() || destination.dim() != 2 || destination.size(0) != destination_rows || entry == state.end() || !entry->tensor.defined() || entry->tensor.dim() != 2 ||
        entry->tensor.size(0) != source_rows || entry->tensor.size(1) != destination.size(1))
     throw std::invalid_argument("query-count transfer requires complete compatible source tensor: " + std::string(name));
   }
   retain_queries = true;
  }
 }
 const auto axes = class_axes();
 std::unordered_map<std::string_view, const detail::ClassTensorAxis*> axis_by_name;
 for (const auto& axis : axes) axis_by_name.emplace(axis.name, &axis);
 std::vector<std::pair<std::int64_t, std::int64_t>> foreground_matches, output_matches, joint_matches;
 std::optional<KeypointTensorLayout> source_keypoints;
 if (config_.has_keypoints()) {
  const auto mask = std::ranges::find(state, std::string_view("_kp_active_mask"), &NormalizedModelStateEntry::name);
  if (mask == state.end()) throw std::invalid_argument("keypoint state is missing its active mask");
  source_keypoints.emplace(KeypointTensorLayout::from_active_mask(mask->tensor));
  if (transfer)
   joint_matches = keypoint_transfer_rows(*source_layout, *source_keypoints, *layout_, keypoint_layout_);
  else if (!std::ranges::equal(source_keypoints->counts(), keypoint_layout_.counts()))
   throw std::invalid_argument("exact keypoint state requires the admitted joint counts");
 }
 if (transfer && source_layout->semantic()) {
  std::vector<std::int64_t> source_slots(source_layout->catalog()->size());
  for (std::size_t slot = 0; slot < source_layout->record().slots.size(); ++slot) {
   const auto& role = source_layout->record().slots[slot];
   if (role.foreground_index) source_slots[*role.foreground_index] = static_cast<std::int64_t>(slot);
  }
  for (std::size_t destination_slot = 0; destination_slot < layout_->record().slots.size(); ++destination_slot) {
   const auto& role = layout_->record().slots[destination_slot];
   if (!role.foreground_index) continue;
   const auto destination_index = *role.foreground_index;
   const auto source_index = source_layout->catalog()->resolve(layout_->catalog()->names()[destination_index]);
   if (!source_index) continue;
   foreground_matches.emplace_back(*source_index, destination_index);
   output_matches.emplace_back(source_slots[*source_index], destination_slot);
  }
 }
 detail::NormalizedModelStateCandidate candidate;
 candidate.destinations.reserve(state.size());
 candidate.tensors.reserve(state.size());
 std::unordered_set<std::string> supplied;
 supplied.reserve(state.size());
 for (const auto& entry : state) {
  if (!supplied.insert(entry.name).second) { throw std::runtime_error("normalized RF-DETR model state contains duplicate name: " + entry.name); }
  torch::Tensor* destination = parameters.find(entry.name);
  if (destination == nullptr) { destination = buffers.find(entry.name); }
  if (destination == nullptr) {
   // Upstream registers this inactive detector buffer even without keypoints.
   // Accept only its exact empty form on models without a keypoint owner.
   if (entry.name == "_kp_active_mask" && entry.tensor.defined() && entry.tensor.scalar_type() == torch::kBool && entry.tensor.dim() == 2 && entry.tensor.size(0) == 0 && entry.tensor.size(1) == 0)
    continue;
   if ((admission == detail::NormalizedModelStateAdmission::RequiredCore || (admission == detail::NormalizedModelStateAdmission::FreshTransfer && !training_supervision_)) &&
       entry.name.starts_with("training_supervision."))
    continue;
   candidate.summary.unexpected_names.push_back(entry.name);
   continue;
  }
  if (retain_queries && (entry.name == kQueryFeatureWeight || entry.name == kReferencePointWeight)) {
   candidate.summary.initialized_names.push_back(entry.name);
   continue;
  }
  torch::Tensor source = entry.tensor;
  if (entry.name == "_kp_active_mask" || entry.name == "transformer.decoder.keypoint_class_mask") {
   const auto expected = entry.name == "_kp_active_mask" ? source_keypoints->active_mask() : source_keypoints->class_mask();
   if (!source.defined() || source.scalar_type() != torch::kBool || !torch::equal(source.to(torch::kCPU), expected))
    throw std::invalid_argument("keypoint state mask disagrees with its admitted schema: " + entry.name);
   if (transfer) source = destination->detach().clone();
  }
  if (source.defined() && (source.is_floating_point() != destination->is_floating_point() || (!source.is_floating_point() && source.scalar_type() != destination->scalar_type())))
   throw std::invalid_argument("checkpoint tensor dtype disagrees with its role: " + entry.name);
  if (transfer) {
   if (const auto found = axis_by_name.find(entry.name); found != axis_by_name.end()) {
    const auto& axis = *found->second;
    const bool joints = axis.coordinates == detail::ClassTensorCoordinates::NamedJoints;
    const bool classifier = axis.coordinates == detail::ClassTensorCoordinates::OutputSlots;
    const bool boxes = axis.coordinates == detail::ClassTensorCoordinates::ForegroundWithBoxes;
    const bool known_axis = joints || classifier || source_layout->record().supervision_in_foreground_order;
    bool compatible = source.defined() && source.dim() == destination->dim();
    for (std::int64_t dimension = 0; compatible && dimension < source.dim(); ++dimension)
     if (dimension != axis.dimension && source.size(dimension) != destination->size(dimension)) compatible = false;
    const auto source_classes = joints ? static_cast<size_t>(source_keypoints->compact_count()) : classifier ? source_layout->output_width() : source_layout->catalog()->size();
    if (compatible && known_axis && source.size(axis.dimension) != static_cast<std::int64_t>(source_classes + (boxes ? 4 : 0))) {
     if (partial) throw std::invalid_argument("class-dependent tensor disagrees with admitted layout: " + entry.name);
     candidate.summary.incompatible_names.push_back(entry.name);
     continue;
    }
    if (compatible) {
     auto adapted = destination->detach().clone();
     if (known_axis && source_layout->semantic()) {
      const auto converted = source.to(destination->device(), destination->scalar_type());
      for (const auto& [from, to] : joints ? joint_matches : classifier ? output_matches : foreground_matches) adapted.select(axis.dimension, to).copy_(converted.select(axis.dimension, from));
      if (boxes) adapted.narrow(axis.dimension, layout_->catalog()->size(), 4).copy_(converted.narrow(axis.dimension, source_layout->catalog()->size(), 4));
     }
     source = std::move(adapted);
    }
   }
  }
  if (!detail::stage_model_state_tensor(candidate, entry.name, source, *destination)) {
   if (partial && axis_by_name.contains(entry.name)) throw std::invalid_argument("class-dependent tensor disagrees with model topology: " + entry.name);
  }
 }
 for (const auto& parameter : parameters) {
  if (!supplied.contains(parameter.key())) { candidate.summary.missing_names.push_back(parameter.key()); }
 }
 for (const auto& buffer : buffers) {
  if (!supplied.contains(buffer.key())) { candidate.summary.missing_names.push_back(buffer.key()); }
 }
 std::ranges::sort(candidate.summary.loaded_names);
 std::ranges::sort(candidate.summary.missing_names);
 std::ranges::sort(candidate.summary.unexpected_names);
 std::ranges::sort(candidate.summary.incompatible_names);
 std::ranges::sort(candidate.summary.initialized_names);
 const bool optional_supervision = transfer || admission == detail::NormalizedModelStateAdmission::RequiredCore;
 const bool missing_required = std::ranges::any_of(candidate.summary.missing_names, [&](const auto& name) { return !optional_supervision || !name.starts_with("training_supervision."); });
 if (!partial && (missing_required || !candidate.summary.unexpected_names.empty() || !candidate.summary.incompatible_names.empty())) {
  std::string message = "normalized RF-DETR model state does not match the model (loaded " + std::to_string(candidate.summary.loaded_names.size()) + ")";
  const auto append = [&](std::string_view kind, const std::vector<std::string>& names) {
   if (names.empty()) return;
   message += "; " + std::string(kind) + " " + std::to_string(names.size()) + ":";
   constexpr std::size_t displayed_names = 3;
   for (std::size_t index = 0; index < std::min(displayed_names, names.size()); ++index) message += " " + names[index];
   if (names.size() > displayed_names) message += " ...";
  };
  append("missing", candidate.summary.missing_names);
  append("unexpected", candidate.summary.unexpected_names);
  append("incompatible", candidate.summary.incompatible_names);
  throw ModelStateAdmissionError(std::move(message), std::move(candidate.summary));
 }
 return candidate;
}
void NativeRfDetrModel::Impl::commit_normalized_state(detail::NormalizedModelStateCandidate candidate) {
 require_mutable();
 torch::NoGradGuard no_grad;
 if (candidate.validate_source) candidate.validate_source();
 std::vector<torch::Tensor> rollback;
 rollback.reserve(candidate.destinations.size());
 for (const auto& destination : candidate.destinations) { rollback.push_back(destination.detach().clone()); }
 std::size_t committed = 0;
 try {
  for (; committed < candidate.destinations.size(); ++committed) { candidate.destinations[committed].copy_(candidate.tensors[committed]); }
  if (candidate.validate_source) candidate.validate_source();
 } catch (...) {
  const std::size_t restore_count = std::min(committed + 1, candidate.destinations.size());
  for (std::size_t index = 0; index < restore_count; ++index) { candidate.destinations[index].copy_(rollback[index]); }
  throw;
 }
}
void NativeRfDetrModel::Impl::optimize_for_inference(int batch_size, bool for_training, CompilationMode mode) {
 this->train(for_training);
 const bool selective = mode == CompilationMode::kSelective;
 // This region contains the only qualified running layers. Their host
 // order and communication must run even on repeated calls of one shape.
 const bool requires_eager_backbone = for_training && !detail::batch_norm_inventory(*this).empty();
 if (requires_eager_backbone && mode == CompilationMode::kFullTrace) throw std::invalid_argument("full-trace training cannot replay synchronized BatchNorm callbacks");
 if (training_supervision_) training_supervision_->configure_compilation(for_training, selective);
 backbone_region_.prepare(for_training, selective && !requires_eager_backbone, batch_size);
 for (const auto& module : modules(false)) {
  if (auto* layer = dynamic_cast<NativeDecoderLayerImpl*>(module.get())) layer->prepare_selective(for_training, selective, batch_size);
  if (auto* head = dynamic_cast<SegmentationHeadImpl*>(module.get())) head->prepare_selective(for_training, selective, batch_size);
 }
 full_trace_.prepare(for_training, mode == CompilationMode::kFullTrace, batch_size);
 observation_modes_[for_training] = mode;
}
void NativeRfDetrModel::Impl::set_force_pytorch_deformable_attn(bool value) {
 force_pytorch_deformable_attn_ = value;
 for (auto& module : this->modules(false)) {
  if (auto* deform = dynamic_cast<MSDeformAttnImpl*>(module.get())) { deform->force_pytorch_deformable_attn_ = value; }
 }
}
NativeRfDetrModel::NativeRfDetrModel(const NativeRfDetrConfig& config, ModelClassLayout layout) : impl_(std::make_unique<Impl>(config, std::move(layout))) {}
const std::shared_ptr<const ResolvedClassLayout>& NativeRfDetrModel::class_layout() const noexcept { return impl_->layout_; }
NativeRfDetrModel::~NativeRfDetrModel() = default;
NativeRfDetrModel::NativeRfDetrModel(NativeRfDetrModel&&) noexcept = default;
NativeRfDetrModel& NativeRfDetrModel::operator=(NativeRfDetrModel&&) noexcept = default;
const NativeRfDetrConfig& NativeRfDetrModel::config() const noexcept { return impl_->config(); }
void NativeRfDetrModel::optimize_for_inference(const std::int32_t batch_size, const bool for_training, const CompilationMode mode) {
 if (for_training) impl_->require_mutable();
 impl_->optimize_for_inference(batch_size, for_training, mode);
}
std::vector<detail::BatchNormLayer> NativeRfDetrModel::batch_norm_inventory() {
 impl_->require_mutable();
 return detail::batch_norm_inventory(*impl_);
}
void NativeRfDetrModel::train(bool enabled) {
 if (enabled) impl_->require_mutable();
 impl_->train(enabled);
}
void NativeRfDetrModel::eval() { impl_->eval(); }
bool NativeRfDetrModel::is_training() const noexcept { return impl_->is_training(); }
void NativeRfDetrModel::invalidate_compilation() {
 impl_->backbone_region_.invalidate();
 impl_->full_trace_.invalidate();
 for (const auto& module : impl_->modules(false)) {
  if (auto* layer = dynamic_cast<NativeDecoderLayerImpl*>(module.get())) layer->invalidate_selective();
  if (auto* head = dynamic_cast<SegmentationHeadImpl*>(module.get())) head->invalidate_selective();
 }
}
void NativeRfDetrModel::to(const torch::Device& device) {
 impl_->require_mutable();
 if (impl_->parameters().front().device() != device) invalidate_compilation();
 impl_->to(device);
}
void NativeRfDetrModel::freeze_inference_weights() {
 if (impl_->immutable_weights_) return;
 if (is_training()) throw std::logic_error("training model must enter evaluation before inference freezing");
 auto weights = std::make_shared<Impl::ImmutableWeights>();
 const auto capture = [](auto values, auto& frozen) {
  for (auto& entry : values) {
   entry.value().set_requires_grad(false);
   frozen.insert(entry.key(), entry.value().detach());
  }
 };
 capture(impl_->named_parameters(true), weights->parameters);
 capture(impl_->named_buffers(true), weights->buffers);
 impl_->immutable_weights_ = std::move(weights);
}
std::shared_ptr<NativeRfDetrModel> NativeRfDetrModel::make_inference_clone(std::int32_t batch_size, CompilationMode mode) const {
 torch::NoGradGuard no_grad;
 mmltk::frameworks::gpu::TerminalCudaRetirementOwner retirement(1U);
 auto terminal = mmltk::frameworks::gpu::ReserveTerminalCudaLease(retirement);
 struct RestoreGenerator final {
  at::Generator generator = at::detail::getDefaultCPUGenerator();
  torch::Tensor state = generator.get_state();
  ~RestoreGenerator() { generator.set_state(state); }
 } restore_generator;
 auto clone = std::make_shared<NativeRfDetrModel>(config(), class_layout()->record());
 clone->set_force_pytorch_deformable_attn(impl_->force_pytorch_deformable_attn_);
 clone->set_force_math_attention(impl_->force_math_attention_);
 const auto source_device = impl_->parameters().front().device();
 try {
  clone->replicate_training_supervision_runtime_from(*this);
  auto weights = impl_->immutable_weights_;
  std::shared_ptr<Impl::ImmutableWeights> snapshot;
  if (!weights) {
   snapshot = std::make_shared<Impl::ImmutableWeights>();
   clone->impl_->immutable_weights_ = snapshot;
   const auto parameters = impl_->named_parameters(true);
   const auto buffers = impl_->named_buffers(true);
   snapshot->copying_sources.reserve(parameters.size() + buffers.size());
   for (const auto& entry : parameters) snapshot->copying_sources.push_back(entry.value());
   for (const auto& entry : buffers) snapshot->copying_sources.push_back(entry.value());
   const auto copy = [](const auto& source, auto& destination) {
    for (const auto& entry : source) destination.insert(entry.key(), entry.value().detach().clone());
   };
   copy(parameters, snapshot->parameters);
   copy(buffers, snapshot->buffers);
   weights = snapshot;
  }
  const auto bind = [](auto owned, const auto& immutable) {
   if (owned.size() != immutable.size()) throw std::logic_error("inference clone state inventory differs");
   for (auto& entry : owned) {
    const auto* value = immutable.find(entry.key());
    if (!value || entry.value().sizes() != value->sizes()) throw std::logic_error("inference clone state shape differs");
    // set_data updates the TensorImpl held by the registered module and its
    // actual member; replacing this by-value dictionary entry would not.
    entry.value().set_data(*value);
    entry.value().set_requires_grad(false);
   }
  };
  bind(clone->impl_->named_parameters(true), weights->parameters);
  bind(clone->impl_->named_buffers(true), weights->buffers);
  // Migrate module-owned derived caches after rebinding registered state.
  clone->impl_->to(source_device);
  clone->impl_->immutable_weights_ = std::move(weights);
  clone->eval();
  clone->optimize_for_inference(batch_size, false, mode);
  if (source_device.is_cuda()) {
   const auto status = cudaStreamSynchronize(mmltk::backend::ml::cuda::getCurrentCUDAStream(source_device.index()).stream());
   if (status != cudaSuccess) throw std::runtime_error("inference clone initialization did not complete: " + std::string(cudaGetErrorString(status)));
  }
  if (snapshot) snapshot->copying_sources.clear();
  return clone;
 } catch (...) {
  if (source_device.is_cuda()) {
   cudaError_t status = cudaSetDevice(source_device.index());
   if (status == cudaSuccess) status = cudaStreamSynchronize(mmltk::backend::ml::cuda::getCurrentCUDAStream(source_device.index()).stream());
   if (status != cudaSuccess) std::move(terminal).Install(mmltk::frameworks::gpu::TerminalCudaCustody::Share(std::move(clone)), status);
  }
  throw;
 }
}
std::vector<torch::Tensor> NativeRfDetrModel::parameters(bool recurse) const { return impl_->parameters(recurse); }
torch::OrderedDict<std::string, torch::Tensor> NativeRfDetrModel::named_parameters(bool recurse) const { return impl_->named_parameters(recurse); }
torch::OrderedDict<std::string, torch::Tensor> NativeRfDetrModel::named_optimizer_parameters() const {
 auto parameters = impl_->named_parameters();
 if (impl_->config_.dec_layers != 0) return parameters;
 std::unordered_set<const c10::TensorImpl*> inactive;
 const auto append = [&](const std::vector<torch::Tensor>& values) {
  for (const auto& tensor : values) inactive.insert(tensor.unsafeGetTensorImpl());
 };
 append(impl_->class_embed->parameters());
 append(impl_->bbox_embed_->parameters());
 append(impl_->refpoint_embed->parameters());
 append(impl_->query_feat->parameters());
 append(static_cast<const NativeTransformerImpl&>(*impl_->transformer_).decoder_parameters());
 for (auto& item : parameters)
  if (inactive.contains(item.value().unsafeGetTensorImpl())) item.value() = item.value().detach();
 return parameters;
}
torch::OrderedDict<std::string, torch::Tensor> NativeRfDetrModel::named_buffers(bool recurse) const { return impl_->named_buffers(recurse); }
void NativeRfDetrModel::replicate_training_supervision_runtime_from(const NativeRfDetrModel& source) {
 impl_->require_mutable();
 impl_->import_training_supervision_runtime(source.impl_->export_training_supervision_runtime());
}
[[nodiscard]] ModelOutputs NativeRfDetrModel::forward(const NestedTensor& batch, bool include_masks, ModelOutputSelection selection) {
 return impl_->forward_impl(batch, include_masks, selection, false);
}
ModelOutputs NativeRfDetrModel::forward_for_onnx_trace(const NestedTensor& batch) {
 detail::ExportTraceModules origins(*impl_);
 return forward(batch, true);
}
ModelOutputs NativeRfDetrModel::forward_observed(const NestedTensor& batch, bool include_masks, std::vector<torch::Tensor>& encoder_indices) {
 if (impl_->observation_modes_[impl_->is_training()] != CompilationMode::kNone) throw std::runtime_error("encoder selection observation requires eager RF-DETR execution");
 encoder_indices.clear();
 return impl_->forward_ordinary(batch, include_masks, ModelOutputSelection::Full, false, nullptr, &encoder_indices);
}
[[nodiscard]] ModelOutputs NativeRfDetrModel::forward_for_match_free(const NestedTensor& batch) { return impl_->forward_for_match_free(batch); }
[[nodiscard]] ModelOutputs NativeRfDetrModel::forward_with_denoising(const NestedTensor& batch, const PreparedTargets& targets, const TrainingStepIdentity& identity) {
 return impl_->forward_with_denoising(batch, targets, identity);
}
void NativeRfDetrModel::initialize_training_supervision(std::uint64_t request_seed) {
 impl_->require_mutable();
 impl_->initialize_training_supervision(request_seed);
}
[[nodiscard]] TrainingLoss NativeRfDetrModel::supervision_loss(const ModelOutputs& outputs, const PreparedTargets& targets, const DeviceLossNormalizer& normalizer, bool training_mode) {
 if (training_mode) impl_->require_mutable();
 return impl_->supervision_loss(outputs, targets, normalizer, training_mode);
}
void NativeRfDetrModel::configure_supervision_timing(const SupervisionTimingSetup& setup) { impl_->configure_supervision_timing(setup); }
[[nodiscard]] ModelStateLoadSummary NativeRfDetrModel::load_normalized_state(const std::vector<NormalizedModelStateEntry>& state, bool strict, const ModelClassLayout* admitted_layout) {
 return impl_->load_normalized_state(state, strict, admitted_layout);
}
[[nodiscard]] detail::NormalizedModelStateCandidate NativeRfDetrModel::stage_normalized_state(const std::vector<NormalizedModelStateEntry>& state, detail::NormalizedModelStateAdmission admission,
 const ResolvedClassLayout* source_layout, std::optional<FreshTransferQueryRetention> query_retention) {
 return impl_->stage_normalized_state(state, admission, source_layout, query_retention);
}
void NativeRfDetrModel::commit_normalized_state(detail::NormalizedModelStateCandidate candidate) { impl_->commit_normalized_state(std::move(candidate)); }
detail::NormalizedModelStateCandidate NativeRfDetrModel::stage_encoder_pretraining(const std::vector<NormalizedModelStateEntry>& source) {
 impl_->require_mutable();
 return impl_->backbone_->at<detail::NativeBackboneImpl>(0).stage_encoder_pretraining(config(), source);
}
void NativeRfDetrModel::set_force_pytorch_deformable_attn(bool value) {
 if (impl_->force_pytorch_deformable_attn_ == value) return;
 invalidate_compilation();
 impl_->set_force_pytorch_deformable_attn(value);
}
void NativeRfDetrModel::set_force_math_attention(bool value) {
 if (impl_->force_math_attention_ == value) return;
 invalidate_compilation();
 impl_->force_math_attention_ = value;
 for (const auto& module : impl_->modules(false)) {
  if (auto* backbone = dynamic_cast<detail::NativeBackboneImpl*>(module.get())) backbone->set_force_math_attention(value);
  if (auto* decoder = dynamic_cast<NativeDecoderLayerImpl*>(module.get())) decoder->force_math_attention_ = value;
 }
}
const void* test_support::FullTraceTestAccess::identity(const NativeRfDetrModel& model, bool training) { return model.impl_->full_trace_.identity(training); }
const void* test_support::FullTraceTestAccess::backbone_identity(const NativeRfDetrModel& model, bool training) { return model.impl_->backbone_region_.identity(training); }
std::shared_ptr<torch::jit::Graph> test_support::FullTraceTestAccess::graph(const NativeRfDetrModel& model, bool training) { return model.impl_->full_trace_.graph(training); }
bool test_support::FullTraceTestAccess::reference_attention(const NativeRfDetrModel& model) { return model.impl_->force_pytorch_deformable_attn_; }
bool test_support::FullTraceTestAccess::math_attention(const NativeRfDetrModel& model) { return model.impl_->force_math_attention_; }
void NativeRfDetrModel::begin_supervised_step_timing() { impl_->begin_supervised_step_timing(); }
void NativeRfDetrModel::end_supervised_step_timing() { impl_->end_supervised_step_timing(); }
void NativeRfDetrModel::begin_criterion_timing() { impl_->begin_criterion_timing(); }
void NativeRfDetrModel::end_criterion_timing() { impl_->end_criterion_timing(); }
SupervisionTimingHandoff NativeRfDetrModel::harvest_supervision_timing() { return impl_->harvest_supervision_timing(); }
}  // namespace mmltk::backend::models::rfdetr
