#pragma once
#include "backend/models/rfdetr/contract/model_config.h"
#include <torch/torch.h>
#include "backend/models/rfdetr/core/compilation/selective_compilation.h"
#include <memory>
#include <span>
#include <utility>
#include <vector>
#include "backend/models/rfdetr/core/detection_types.h"
#include "backend/models/rfdetr/core/model_fwd.h"

namespace torch::jit {
struct Graph;
}

namespace mmltk::backend::models::rfdetr {
namespace test_support {
/// Exposes trace identities and attention choices for model compilation checks.
struct FullTraceTestAccess {
  /// Returns a borrowed identity for the selected mode’s full-model trace.
  static const void* identity(const NativeRfDetrModel& model, bool training);
  /// Exposes the backbone capture identity independently of the full-model graph.
  static const void* backbone_identity(const NativeRfDetrModel& model, bool training);
  /// Shares the selected mode’s recorded full graph for inspection when available.
  static std::shared_ptr<torch::jit::Graph> graph(const NativeRfDetrModel& model, bool training);
  /// Reports whether the model uses the reference attention implementation.
  static bool reference_attention(const NativeRfDetrModel& model);
  /// Reports whether the model has been instructed to use math attention.
  static bool math_attention(const NativeRfDetrModel& model);
};

/// Provides access to the actual projector convolution for isolated numerical checks.
struct ProjectorConvTestAccess {
  /// Creates a channel-preserving pointwise projector convolution with layer normalization.
  static std::shared_ptr<torch::nn::Module> make(int64_t channels);
  /// Applies a projector convolution module created by this test accessor to the supplied features.
  static torch::Tensor invoke(torch::nn::Module& module, const torch::Tensor& input);
};
}  // namespace test_support

/// Computes log odds after clamping probabilities to the unit interval and flooring both ratio
/// operands by epsilon.
torch::Tensor inverse_sigmoid(const torch::Tensor& x, double eps = 1e-5);

/// Builds a sequence of linear projections with ReLU between hidden stages.
class MlpImpl : public torch::nn::Module {
public:
  /// Connects the requested input, hidden and output widths and rejects nonpositive layer counts.
  MlpImpl(int64_t input_dim, int64_t hidden_dim, int64_t output_dim, int64_t num_layers);
  /// Applies successive projections and leaves the last layer unactivated.
  torch::Tensor forward(torch::Tensor x);
  /// Batches a nonempty set of equal-depth networks over corresponding leading input slices.
  static torch::Tensor grouped_forward(torch::Tensor x, std::span<const MlpImpl* const> groups);

private:
  /// Counts projections and identifies the stage that omits activation.
  int64_t num_layers_ = 0;
  /// Owns the registered linear stages in forward order.
  torch::nn::ModuleList layers{nullptr};
};

/// Provides a Torch module handle for registering and sharing the multilayer projection.
TORCH_MODULE(Mlp);
/// Names the concrete detection MLP implementation for RF-DETR consumers.
using RfDetrMlpImpl = MlpImpl;
/// Provides the RF-DETR alias for shared Torch ownership of the multilayer projection.
using RfDetrMlp = Mlp;

/// Projects hidden features into independent class scores and box estimates.
class DetectionHeadImpl : public torch::nn::Module {
public:
  /// Registers a classifier and a three-layer box regressor with four outputs.
  DetectionHeadImpl(int64_t hidden_dim, int64_t num_classes);
  /// Returns raw class logits paired with sigmoid-normalized box coordinates.
  std::pair<torch::Tensor, torch::Tensor> forward(const torch::Tensor& hs);
  /// Maps each hidden query directly to class logits.
  torch::nn::Linear class_embed{nullptr};
  /// Predicts four box components before sigmoid normalization.
  Mlp bbox_embed{nullptr};
};

/// Manages shared ownership of the registered classification and regression head.
TORCH_MODULE(DetectionHead);

/// Encodes two-dimensional image positions with alternating sine and cosine frequencies.
class PositionEmbeddingSineImpl : public torch::nn::Module {
public:
  /// Configures features per axis and frequency temperature, requiring normalization for an
  /// explicit scale.
  PositionEmbeddingSineImpl(int64_t num_pos_feats = 64, double temperature = 10000.0,
                            bool normalize = false, c10::optional<double> scale = c10::nullopt);
  /// Settles CUDA cache readiness before retiring leased events.
  ~PositionEmbeddingSineImpl() override;
  /// Requires a defined nested padding mask and encodes the valid coordinates.
  torch::Tensor forward(const NestedTensor& tensor_list, bool align_dim_orders = false) const;
  /// Accumulates valid positions along each axis and emits channel-first or
  /// height-width-batch-channel embeddings.
  torch::Tensor forward_mask(const torch::Tensor& mask, bool align_dim_orders = false) const;
  /// Expands a cached grid over positive batch and spatial dimensions, with CUDA entries restricted
  /// to one device and sixteen slots.
  torch::Tensor forward_full_valid(int64_t batch_size, int64_t height, int64_t width,
                                   const torch::Device& device,
                                   bool align_dim_orders = false) const;

private:
  struct FullValidCache;
  /// Constructs a contiguous single-image grid over one-based valid coordinates on the requested
  /// device.
  torch::Tensor build_full_valid_base(int64_t height, int64_t width, const torch::Device& device,
                                      bool align_dim_orders) const;
  /// Sets the channel count for each of the two positional axes.
  int64_t num_pos_feats_ = 64;
  /// Controls the spacing of sinusoidal frequency bands.
  double temperature_ = 10000.0;
  /// Scales cumulative coordinates relative to their valid axis lengths when enabled.
  bool normalize_ = false;
  /// Gives the normalized angular extent, defaulting to two pi.
  double scale_ = 0.0;
  /// Retains reusable base grids and their cross-stream readiness events.
  mutable std::unique_ptr<FullValidCache> full_valid_cache_;
};

/// Shares a positional encoder and its per-module full-image cache.
TORCH_MODULE(PositionEmbeddingSine);

/// Refines spatial mask features with channelwise convolution and a pointwise residual branch.
class DepthwiseConvBlockImpl : public torch::nn::Module {
public:
  /// Creates a same-size depthwise block and registers channel scaling only for a positive initial
  /// value.
  explicit DepthwiseConvBlockImpl(int64_t dim, double layer_scale_init_value = 0.0);
  /// Applies the segmentation depthwise kernel and adds its transformed output to the input.
  torch::Tensor forward(torch::Tensor x);
  /// Normalizes and projects convolved features channels-last, then restores channel-first order
  /// for the residual sum.
  torch::Tensor pointwise_tail(const torch::Tensor& residual, torch::Tensor convolved);
  /// Owns the padded three-by-three filter and bias for each channel.
  torch::nn::Conv2d dwconv{nullptr};
  /// Normalizes all feature channels at each spatial position.
  torch::nn::LayerNorm norm{nullptr};
  /// Mixes channels at each pixel without changing feature width.
  torch::nn::Linear pwconv1{nullptr};
  /// Applies GELU to the projected spatial features.
  torch::nn::GELU act{nullptr};
  /// Optionally scales each channel of the depthwise residual branch.
  torch::Tensor gamma;
};

/// Holds a registered residual block for spatial segmentation refinement.
TORCH_MODULE(DepthwiseConvBlock);

/// Refines query features with a normalized feed-forward residual.
class MlpBlockImpl : public torch::nn::Module {
public:
  /// Registers fourfold hidden expansion and optional positive channel scaling.
  explicit MlpBlockImpl(int64_t dim, double layer_scale_init_value = 0.0);
  /// Normalizes, expands, activates and projects query features before adding the original
  /// residual.
  torch::Tensor forward(torch::Tensor x);
  /// Normalizes each input query ahead of the hidden projection.
  torch::nn::LayerNorm norm_in{nullptr};
  /// Stores the expansion, GELU and width-restoring projection in evaluation order.
  torch::nn::ModuleList layers{nullptr};
  /// Optionally scales the query refinement before the residual addition.
  torch::Tensor gamma;
};

/// Wraps the residual query network for module registration and shared use.
TORCH_MODULE(MlpBlock);

/// Combines spatial and query embeddings to produce dense or factorized mask predictions.
class SegmentationHeadImpl : public torch::nn::Module {
public:
  /// Configures the query trace and every spatial stage for one mode and batch size.
  void prepare_selective(bool training, bool enabled, int batch_size);
  /// Drops recorded segmentation regions so changed state is captured on subsequent calls.
  void invalidate_selective();
  /// Requires nonnegative block count and positive downsampling and optional bottleneck ratios.
  SegmentationHeadImpl(int64_t in_dim, int64_t num_blocks,
                       c10::optional<int64_t> bottleneck_ratio = 1,
                       int64_t downsample_ratio = kSegmentationMaskDownsample);
  /// Returns per-stage dense query mask logits by contracting projected features and adding the
  /// shared bias.
  std::vector<torch::Tensor> forward(const torch::Tensor& spatial_features,
                                     const std::vector<torch::Tensor>& query_features,
                                     std::pair<int64_t, int64_t> image_size,
                                     bool skip_blocks = false,
                                     ModelOutputSelection selection = ModelOutputSelection::Full);
  /// Returns the projected factors and bias for deferred mask evaluation at selected queries or
  /// points.
  std::vector<SparsePredMasks> sparse_forward(const torch::Tensor& spatial_features,
                                              const std::vector<torch::Tensor>& query_features,
                                              std::pair<int64_t, int64_t> image_size,
                                              bool skip_blocks = false);
  /// Owns successive spatial refinements corresponding to decoder prediction stages.
  torch::nn::ModuleList blocks{nullptr};
  /// Optionally reduces spatial channels to the shared mask interaction width.
  torch::nn::Conv2d spatial_features_proj{nullptr};
  /// Refines the query embeddings before any bottleneck projection.
  MlpBlock query_features_block{nullptr};
  /// Optionally maps refined queries to the same width as projected spatial features.
  torch::nn::Linear query_features_proj{nullptr};
  /// Offsets every reconstructed mask logit with a learned scalar.
  torch::Tensor bias;

private:
  /// Pairs spatial stages and query features according to selection mode and rejects inconsistent
  /// query counts.
  template <typename Output, typename MakeOutput>
  std::vector<Output> collect_head_outputs(const torch::Tensor& spatial_features,
                                           const std::vector<torch::Tensor>& query_features,
                                           std::pair<int64_t, int64_t> image_size, bool skip_blocks,
                                           ModelOutputSelection selection,
                                           MakeOutput&& make_output);
  /// Applies the spatial bottleneck when configured or returns the existing feature handle.
  torch::Tensor project_spatial_features(const torch::Tensor& spatial_features);
  /// Runs query refinement and optional width projection through the dynamic query region.
  torch::Tensor project_query_features(const torch::Tensor& query_features);
  /// Bilinearly resizes the feature map to image height and width divided by the configured ratio.
  torch::Tensor resize_spatial_features(const torch::Tensor& spatial_features,
                                        std::pair<int64_t, int64_t> image_size) const;
  /// Caches query projection while allowing batch and query counts to vary.
  detail::SelectiveTensorRegion query_region_{"segmentation_query", true};
  /// Keeps independent traces for each spatial block’s pointwise and projection work.
  std::vector<std::unique_ptr<detail::SelectiveTensorRegion>> spatial_regions_;
  /// Divides input image dimensions to determine mask resolution.
  int64_t downsample_ratio_{};
  /// Specifies the shared contraction width of spatial and query projections.
  int64_t interaction_dim_ = 0;
  /// Bypasses the spatial pointwise projection when the head has no bottleneck.
  bool use_spatial_identity_ = false;
  /// Skips the final linear projection after query refinement when the head has no bottleneck.
  bool use_query_identity_ = false;
};

/// Shares the registered segmentation modules and selective capture state.
TORCH_MODULE(SegmentationHead);
}  // namespace mmltk::backend::models::rfdetr
