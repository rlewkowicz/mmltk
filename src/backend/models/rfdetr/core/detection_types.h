#pragma once
#include <torch/types.h>
#include <c10/cuda/CUDAStream.h>
#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <span>
#include <meta>
#include <type_traits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <memory>
#include "backend/data/catalog/class_catalog.h"
#include "backend/models/rfdetr/contract/output_roles.h"
#include "reflected_tensor_packet.h"
#include "supervision/criterion_terms.h"

namespace mmltk::backend::models::rfdetr {
/// Associates named detection tensors with handles in deterministic key order.
using TensorMap = std::map<std::string, torch::Tensor>;

/// Views a single image’s metadata and instance slices under the parent target batch’s consumer
/// lease.
struct PreparedTarget {
  /// Identifies the source image when batch identity metadata is available.
  torch::Tensor image_id;
  /// Gives the original height and width in pixels for coordinate recovery.
  torch::Tensor orig_size;
  /// Aliases the original size in target views constructed from the aggregate batch.
  torch::Tensor size;
  /// Contains one normalized center, width and height tuple per target.
  torch::Tensor boxes;
  /// Provides the model class index for each instance in box order.
  torch::Tensor labels;
  /// Carries the area supplied for each target instance.
  torch::Tensor area;
  /// Marks instances annotated as crowds in the dataset.
  torch::Tensor iscrowd;
  /// Stores normalized x and y with source visibility codes zero through two, padding unused rows
  /// with zeros.
  torch::Tensor keypoints;
  /// Counts active joint rows for each target before padding.
  torch::Tensor keypoint_counts;
};

/// Combines bit-packed instance masks with optional inverse geometry and augmentation metadata for
/// sampled supervision.
struct PackedTargetMasks {
  /// Enables structural traversal of the nested mask tensors for resource management.
  static constexpr bool tensor_packet = true;
  /// Creates an empty mask packet with zero spatial extent.
  PackedTargetMasks() = default;

  /// Takes the packed storage and pixel dimensions with optional target and occluder mappings and
  /// erasure data.
  PackedTargetMasks(torch::Tensor packed_bits, int64_t mask_height, int64_t mask_width,
                    torch::Tensor transforms = {}, torch::Tensor occluder_indices = {},
                    torch::Tensor occluder_transforms = {}, torch::Tensor spatial_erasure = {})
      : bits(std::move(packed_bits)),
        height(mask_height),
        width(mask_width),
        inverse_transforms(std::move(transforms)),
        occluder_mask_indices(std::move(occluder_indices)),
        occluder_inverse_transforms(std::move(occluder_transforms)),
        erasure(std::move(spatial_erasure)) {}

  /// Stores foreground bits indexed by physical target and source pixel.
  torch::Tensor bits;
  /// Specifies the source mask height in pixels.
  int64_t height = 0;
  /// Specifies the source mask width in pixels.
  int64_t width = 0;
  /// Maps sampled output locations back to the source of each transformed mask.
  torch::Tensor inverse_transforms;
  /// Identifies masks whose foreground occludes the corresponding target.
  torch::Tensor occluder_mask_indices;
  /// Maps sample locations into the occluding masks’ coordinate frames.
  torch::Tensor occluder_inverse_transforms;
  /// Stores contiguous canonical spatial-erasure object bytes, one record per target.
  torch::Tensor erasure;
};

/// Collects shared per-image and per-instance tensors with physical ranges for a supervised batch.
struct PreparedTargets {
  /// Supplies stable per-target identities for point sampling independent of physical packing.
  torch::Tensor sampling_keys;
  /// Separates deterministic mask draws by logical microbatch.
  std::uint64_t microbatch_key = 0;
  /// Counts images, including those without target instances.
  std::size_t batch_size = 0;
  /// Stores source identities in batch order for per-image views.
  torch::Tensor all_image_ids;
  /// Provides one original pixel height and width pair per image.
  torch::Tensor orig_sizes;
  /// Marks spatial padding in the batched image tensor.
  torch::Tensor nested_mask;
  /// Indexes normalized center-format boxes by physical target slot.
  torch::Tensor all_boxes;
  /// Stores physical target class indices used by matching and loss gathers.
  torch::Tensor all_labels;
  /// Preserves instance area metadata across the aggregate target allocation.
  torch::Tensor all_area;
  /// Carries crowd flags aligned with the physical box rows.
  torch::Tensor all_iscrowd;
  /// Stores padded joint coordinates and visibility by physical target.
  torch::Tensor all_keypoints;
  /// Records each target’s admitted joint count within the padded inventory.
  torch::Tensor all_keypoint_counts;
  /// Keeps the class and joint schema alive for consumers of this batch.
  std::shared_ptr<const mmltk::backend::data::catalog::ClassCatalog> class_catalog;
  /// Provides device-side starting slots for each image’s target range.
  torch::Tensor target_offsets;
  /// Provides device-side valid instance counts for matcher and loss kernels.
  torch::Tensor target_counts;
  /// Maps logical target positions to physical storage for indexed mask processing.
  torch::Tensor target_indices;
  /// Supplies packed segmentation targets when the batch supports mask supervision.
  std::optional<PackedTargetMasks> packed_masks;
  /// Gives the first physical instance slot for each image on the host.
  std::vector<int64_t> offsets;
  /// Gives the valid host-side length of each image’s target range.
  std::vector<int64_t> counts;
  /// Borrows the dataset split name for this prepared batch.
  std::string_view split;
  /// Carries the query budget resolved for this dataset into supervision.
  int64_t resolved_query_count = 0;
  /// Returns views sharing the batch’s storage and lease, rejecting invalid indices or inconsistent
  /// ranges.
  [[nodiscard]] PreparedTarget image(std::size_t index) const;

  /// Records each defined CUDA allocation on the consumer stream, including nested mask storage.
  void record_stream(const c10::cuda::CUDAStream& stream) const {
    const auto record = [&stream](const torch::Tensor& tensor) {
      if (tensor.defined() && tensor.device().is_cuda()) {
        tensor.record_stream(stream);
      }
    };
    // All per-image aliases share these aggregate allocations.
    visit_tensor_packet<false>(*this, record);
  }
};

/// Partitions ordinary supervised decoder queries into equal independent groups.
struct SupervisedQueryLayout {
  /// Counts independent assignment groups, defaulting to one.
  int64_t groups = 1;
  /// Specifies the ordinary query width of a single group.
  int64_t queries_per_group = 0;

  /// Returns the ordinary query count across all groups.
  [[nodiscard]] int64_t total_queries() const noexcept { return groups * queries_per_group; }
};

/// Describes ordinary and denoising query partitions and the padding used for decoder attention.
struct DecoderQueryLayout {
  /// Specifies the assignment groups retained for ordinary detection.
  SupervisedQueryLayout ordinary;
  /// Counts replicated denoising groups, with zero disabling the branch.
  int64_t denoising_groups = 0;
  /// Gives the padded target capacity of each denoising group.
  int64_t denoising_queries_per_group = 0;
  /// Masks padded denoising keys during decoder attention.
  torch::Tensor denoising_key_padding;
  /// Marks the denoising positions with real supervised targets.
  torch::Tensor denoising_valid_slots;

  /// Requires both a positive denoising group count and nonempty groups.
  [[nodiscard]] bool has_denoising() const noexcept {
    return denoising_groups > 0 && denoising_queries_per_group > 0;
  }

  /// Returns the padded number of denoising positions per image.
  [[nodiscard]] int64_t denoising_queries() const noexcept {
    return denoising_groups * denoising_queries_per_group;
  }

  /// Returns the combined ordinary and denoising decoder width.
  [[nodiscard]] int64_t total_queries() const noexcept {
    return ordinary.total_queries() + denoising_queries();
  }
};

/// Retains mask factors so consumers can reconstruct only the selected predictions.
struct SparsePredMasks {
  /// Provides the shared per-image feature map sampled or multiplied by query embeddings.
  torch::Tensor spatial_features;
  /// Stores coefficients that project spatial features into query-specific mask logits.
  torch::Tensor query_features;
  /// Adds the learned offset to the reconstructed mask scores.
  torch::Tensor bias;
};

/// Pairs noisy decoder inputs with clean targets for direct denoising supervision.
struct DenoisingQueryBatch {
  /// Carries the generated query embeddings from perturbed target inputs.
  torch::Tensor content;
  /// Supplies noisy box references in normalized image coordinates.
  torch::Tensor normalized_references;
  /// Preserves ground-truth classes before label perturbation.
  torch::Tensor original_labels;
  /// Keeps the original normalized boxes as reconstruction targets.
  torch::Tensor original_boxes;
  /// Distinguishes replicated target slots from denoising padding.
  torch::Tensor valid_slots;
  /// Links valid denoising slots back to physical targets for mask sampling.
  torch::Tensor target_indices;
  /// Describes group boundaries and attention padding for the augmented decoder input.
  DecoderQueryLayout layout;
  /// Provides a repeatable random seed for this batch’s denoising mask loss.
  std::uint64_t mask_sampling_seed = 0;
};

/// Contains the denoising partition of a single decoder prediction.
struct DenoisingOutputLayer {
  /// Provides class scores before sigmoid for the noisy queries.
  torch::Tensor pred_logits;
  /// Contains normalized box reconstructions for denoising positions.
  torch::Tensor pred_boxes;
  /// Retains optional mask factors for directly supervised denoising queries.
  std::optional<SparsePredMasks> sparse_pred_masks{};
};

/// Groups denoising predictions and their known target correspondences separately from ordinary
/// matching.
struct DenoisingOutputs {
  /// Holds the final denoising layer used for reconstruction loss.
  DenoisingOutputLayer main;
  /// Stores intermediate denoising predictions in decoder order.
  std::vector<DenoisingOutputLayer> aux_outputs;
  /// Supplies the clean class target shared by all denoising layers.
  torch::Tensor original_labels;
  /// Supplies the unperturbed center-format box for each supervised slot.
  torch::Tensor original_boxes;
  /// Excludes padded replicas from denoising loss evaluation.
  torch::Tensor valid_slots;
  /// Maps reconstructed instances to packed ground-truth mask rows.
  torch::Tensor target_indices;
  /// Reports the number of target replications used in denoising normalization.
  int64_t groups = 0;
  /// Gives the padded denoising width used to interpret each replication.
  int64_t queries_per_group = 0;
  /// Preserves the forward pass’s seed for reproducible denoising point draws.
  std::uint64_t mask_sampling_seed = 0;
};
/// Controls whether the model retains intermediate prediction layers.
enum class ModelOutputSelection : std::uint8_t {
  /// Requests the complete output structure including configured supervision branches.
  Full,
  /// Requests final predictions without the ordinary auxiliary layer inventory.
  Final
};

/// Combines required classification and box tensors with optional layer-specific supervision
/// outputs.
struct OutputLayer {
  /// Stores raw classification scores by image, query and physical class slot.
  torch::Tensor pred_logits;
  /// Stores normalized center coordinates and extents for each predicted query.
  torch::Tensor pred_boxes;
  /// Retains embeddings when a downstream objective needs query representations.
  std::optional<torch::Tensor> query_features;
  /// Describes the ordinary query grouping when available for this layer.
  std::optional<SupervisedQueryLayout> query_layout;
  /// Contains dense per-query mask logits for segmentation consumers.
  std::optional<torch::Tensor> pred_masks;
  /// Indexes joint predictions by batch, query, padded physical joint slot and packet channel.
  std::optional<torch::Tensor> pred_keypoints;
  /// Defers dense mask construction through optional feature factors.
  std::optional<SparsePredMasks> sparse_pred_masks;

  /// Visits required tensor members in declaration order while preserving the caller’s access
  /// qualifiers.
  template <class Self, class Visitor>
  void for_each_required_tensor(this Self&& self, Visitor&& visit) {
    template for (constexpr auto member :
                  std::define_static_array(std::meta::nonstatic_data_members_of(
                      ^^OutputLayer, std::meta::access_context::current()))) {
      if constexpr (std::is_same_v<std::remove_cvref_t<decltype(self.[:member:])>, torch::Tensor>)
        visit(self.[:member:]);
    }
  }
};

/// Collects ordinary prediction layers and any separate directly supervised denoising branch.
struct ModelOutputs {
  /// Provides the primary prediction layer consumed by inference and matching.
  OutputLayer main;
  /// Retains intermediate predictions for auxiliary objectives in layer order.
  std::vector<OutputLayer> aux_outputs;
  /// Holds encoder proposal predictions for two-stage supervision when emitted.
  std::optional<OutputLayer> enc_outputs;
  /// Contains known-correspondence predictions excluded from ordinary layer traversal.
  std::optional<DenoisingOutputs> denoising;

  /// Visits the main layer, each auxiliary and any encoder with their criterion identities.
  template <class Self, class Visitor>
  void for_each_layer(this Self& self, Visitor&& visit) {
    static constexpr auto members = std::define_static_array(
        std::meta::nonstatic_data_members_of(^^ModelOutputs, std::meta::access_context::current()));
    static_assert(members.size() == 4, "classify each model output exactly once");
    template for (constexpr auto member : members) {
      auto& field = self.[:member:];
      /// Classifies the reflected layer container independently of the owner’s const and reference
      /// qualifiers.
      using Field = std::remove_cvref_t<decltype(field)>;
      if constexpr (std::is_same_v<Field, OutputLayer>) {
        static_assert(member == members[0]);
        visit(CriterionLayer{}, field);
      } else if constexpr (std::is_same_v<Field, std::vector<OutputLayer>>) {
        static_assert(member == members[1]);
        for (std::size_t i = 0; i < field.size(); ++i)
          visit(CriterionLayer::auxiliary(i), field[i]);
      } else if constexpr (std::is_same_v<Field, std::optional<OutputLayer>>) {
        static_assert(member == members[2]);
        if (field)
          visit(CriterionLayer::encoder(), *field);
      } else {
        static_assert(
            member == members[3] && std::is_same_v<Field, std::optional<DenoisingOutputs>>,
            "exclude only denoising outputs");
      }
    }
  }

  /// Returns borrowed layer pointers in criterion order for an lvalue owner whose storage must
  /// remain stable.
  template <class Self>
  [[nodiscard]] std::vector<const OutputLayer*> ordinary_layers(this Self&& self)
    requires std::is_lvalue_reference_v<Self>
  {
    std::vector<const OutputLayer*> layers;
    layers.reserve(1 + self.aux_outputs.size() + self.enc_outputs.has_value());
    self.for_each_layer(
        [&](CriterionLayer, const OutputLayer& layer) { layers.push_back(&layer); });
    return layers;
  }
};

/// Keeps the target-count divisor on the execution device for supervision.
struct DeviceLossNormalizer {
  /// Supplies a scalar float32 target count on the prediction device before objective-specific
  /// clamping.
  torch::Tensor target_count;
};

/// Configures the capacity and placement of optional supervision profiling.
struct SupervisionTimingSetup {
  /// Selects the device where supervision timing events are recorded.
  torch::Device device = torch::kCPU;
  /// Bounds accumulated loss measurements before handoff, defaulting to one.
  std::size_t maximum_accumulated_losses = 1;
  /// Requests timing collection when profiling is active.
  bool profiling_enabled = false;
};

/// Summarizes timing lease progress at a supervision handoff.
struct SupervisionTimingHandoff {
  /// Counts timing leases completed by the handoff.
  std::size_t completed_leases = 0;
  /// Counts timing leases still awaiting completion after the handoff.
  std::size_t outstanding_leases = 0;
};

/// Identifies a training step for repeatable supervision draws.
struct TrainingStepIdentity {
  /// Provides the training run’s base randomness for the step.
  std::uint64_t seed = 0;
  /// Distinguishes repeated passes over the same training examples.
  std::uint64_t epoch = 0;
  /// Records the participant rank independently of the seed used for repeatable denoising draws.
  std::uint32_t rank = 0;
  /// Distinguishes batches within the current training sequence.
  std::uint64_t batch_sequence = 0;
};

/// Groups classification, localization and optional segmentation contributions to a training
/// objective.
struct TrainingLossComponents {
  /// Accumulates classification penalties including any supervised background terms.
  torch::Tensor classification;
  /// Accumulates coordinate L1 penalties for supervised boxes.
  torch::Tensor box;
  /// Accumulates the generalized overlap penalty on supervised boxes.
  torch::Tensor giou;
  /// Holds sampled mask cross-entropy when segmentation is active.
  torch::Tensor mask_ce{};
  /// Holds the sampled Dice contribution for predicted foreground masks.
  torch::Tensor mask_dice{};
};

/// Combines per-term losses with a differentiable total and branch-specific breakdowns.
struct TrainingLoss : TrainingLossComponents {
  /// Provides the scalar objective used for backpropagation.
  torch::Tensor total;
  /// Reports the contribution attributed to query correspondence supervision.
  torch::Tensor correspondence;
  /// Reports the contribution from reconstructing clean targets with noisy queries.
  torch::Tensor denoising;
  /// Collects intermediate supervision terms separately from the main layer.
  torch::Tensor auxiliary;
  /// Isolates primary-layer components before combining auxiliary or denoising losses.
  TrainingLossComponents main;
};

static_assert([] consteval {
  std::size_t count = 0;
  CriterionSchema::visit_components<TrainingLossComponents>([&]<auto, auto, auto> { ++count; });
  return count == std::meta::nonstatic_data_members_of(^^TrainingLossComponents,
                                                       std::meta::access_context::current())
                      .size();
}());

/// Projects the prediction tensors and borrowed joint schema needed for inference postprocessing.
struct OutputTensors {
  /// Exposes unnormalized scores in physical classifier order.
  torch::Tensor pred_logits;
  /// Exposes normalized box tensors aligned with the score queries.
  torch::Tensor pred_boxes;
  /// Supplies segmentation logits only when included in the inference projection.
  std::optional<torch::Tensor> pred_masks{};
  /// Provides optional per-query joint predictions in canonical packet order.
  std::optional<torch::Tensor> pred_keypoints{};
  /// Borrows the model’s joint count for each physical class throughout postprocessing.
  std::span<const std::uint16_t> keypoints_per_class{};
};

namespace detail {
/// Resolves each output role to a member at compile time and rejects missing or wrongly optional
/// tensors.
template <class Owner>
consteval auto output_role_members() {
  std::array<std::meta::info, kRfdetrExecutableOutputCount> result{};
  RfdetrOutputSchema::visit([&]<RfdetrOutputRole Role>(RfdetrOutputPolicy facts) {
    template for (constexpr auto member :
                  std::define_static_array(std::meta::nonstatic_data_members_of(
                      ^^Owner, std::meta::access_context::current()))) {
      if (std::meta::identifier_of(member) == facts.name) {
        /// Determines whether the resolved field has the required tensor or optional tensor
        /// representation.
        using Tensor = typename[:std::meta::type_of(member):];
        if (facts.task ? !std::is_same_v<Tensor, std::optional<torch::Tensor>>
                       : !std::is_same_v<Tensor, torch::Tensor>)
          throw "RF-DETR output role has the wrong required/optional tensor type";
        result[RfdetrOutputSchema::index<Role>()] = member;
        return;
      }
    }
    throw "RF-DETR output role has no matching tensor member";
  });
  return result;
}

/// Binds canonical output roles to ordinary model layer members once for all visitors.
inline constexpr auto kOutputLayerRoleMembers = output_role_members<OutputLayer>();
/// Binds the same roles to inference tensor members at the projection boundary.
inline constexpr auto kOutputTensorRoleMembers = output_role_members<OutputTensors>();
}  // namespace detail

/// Centralizes role-based traversal and storage-sharing projections of model outputs.
struct RfdetrOutputProjection final {
  /// Selects a contiguous interval along the leading batch dimension.
  struct BatchSlice {
    /// Gives the zero-based first image retained from the source layer.
    std::int64_t start;
    /// Specifies the number of consecutive images in the view.
    std::int64_t count;
  };

  /// Shares all or a slice of layer storage, optionally omits masks and borrows joint counts from
  /// the model configuration.
  [[nodiscard]] static OutputTensors batch_view(const OutputLayer& layer,
                                                std::optional<BatchSlice> slice, bool include_masks,
                                                std::span<const std::uint16_t> keypoints_per_class);

  /// Invokes a typed visitor for each canonical output role with its policy and corresponding
  /// tensor member.
  template <class Self, class Visitor>
  static void visit(Self&& output, Visitor&& visitor) {
    /// Selects the validated role map for a layer or inference tensor projection.
    using Owner = std::remove_cvref_t<Self>;
    static_assert(std::is_same_v<Owner, OutputLayer> || std::is_same_v<Owner, OutputTensors>);
    RfdetrOutputSchema::visit([&]<RfdetrOutputRole Role>(RfdetrOutputPolicy facts) {
      constexpr auto index = RfdetrOutputSchema::index<Role>();
      constexpr auto member = std::is_same_v<Owner, OutputLayer>
                                  ? detail::kOutputLayerRoleMembers[index]
                                  : detail::kOutputTensorRoleMembers[index];
      visitor.template operator()<Role>(facts, output.[:member:]);
    });
  }
};

/// Requires defined boxes and logits of the expected type, permitting FP32 boxes and FP32 logits
/// promoted with a pose packet.
void assert_inference_output_dtype(const OutputLayer&, at::ScalarType expected_dtype,
                                   const char* context);
struct NativeRfDetrConfig;
enum class CompilationMode : std::uint8_t;

/// Defines matching, normalization and objective weights for ordinary RF-DETR supervision.
struct DetectionConfig {
  /// Projects model settings, clamps the world size to at least one and populates weights for
  /// active outputs.
  [[nodiscard]] static DetectionConfig from_model(const NativeRfDetrConfig&,
                                                  std::int64_t world_size, CompilationMode);
  /// Supplies the configured class count for criterion target construction.
  int64_t num_classes = 0;
  /// Controls how many independent query groups match each training image.
  int64_t group_detr = 1;
  /// Determines the number of potential intermediate decoder loss layers.
  int64_t dec_layers = 0;
  /// Limits the number of ranked predictions selected per image.
  int64_t num_select = 300;
  /// Records the number of distributed participants used by the objective.
  int64_t world_size = 1;
  /// Keeps the divisor independent of the group count when summing grouped losses.
  bool sum_group_losses = false;
  /// Selects varifocal classification when neither IoU-aware nor position-supervised loss takes
  /// priority.
  bool use_varifocal_loss = false;
  /// Weights classification by localization quality and probability error unless IoU-aware loss
  /// takes priority.
  bool use_position_supervised_loss = false;
  /// Requests binary cross-entropy with separately weighted positives and negatives.
  bool ia_bce_loss = false;
  /// Enables loss weights for intermediate decoder predictions.
  bool aux_loss = false;
  /// Includes encoder loss weights when a two-stage model has decoder layers.
  bool two_stage = false;
  /// Admits mask matching and segmentation terms for mask-capable models.
  bool include_masks = false;
  /// Defines active joints for each physical class, leaving pose terms disabled when empty.
  std::vector<std::uint16_t> keypoints_per_class;
  /// Scales the absolute coordinate error of annotated joints.
  double keypoint_l1_loss_coef = 0.0;
  /// Scales supervision for whether joints are annotated and findable.
  double keypoint_findable_loss_coef = 0.0;
  /// Scales the visible-versus-other classification penalty for active joint slots.
  double keypoint_visible_loss_coef = 0.0;
  /// Scales the joint localization negative log likelihood.
  double keypoint_nll_loss_coef = 0.0;
  /// Permits lane-local tracing of supported loss operations in selective compilation mode.
  bool use_jit_traced_loss_ops = false;
  /// Controls the mask point budget through the sampling divisor, defaulting to sixteen.
  int64_t mask_point_sample_ratio = 16;
  /// Sets the positive-class balancing factor for focal matching and classification.
  double focal_alpha = 0.25;
  /// Weights the classification objective in the combined detection loss.
  double cls_loss_coef = 1.0;
  /// Weights the coordinate L1 objective after matching.
  double bbox_loss_coef = 1.0;
  /// Weights the generalized IoU objective after matching.
  double giou_loss_coef = 1.0;
  /// Scales sampled mask binary cross-entropy in the objective.
  double mask_ce_loss_coef = 1.0;
  /// Scales the foreground Dice objective for mask supervision.
  double mask_dice_loss_coef = 1.0;
  /// Weights the classification contribution to assignment costs.
  double set_cost_class = 1.0;
  /// Weights box coordinate distance when selecting assignments.
  double set_cost_bbox = 1.0;
  /// Weights generalized box overlap when selecting assignments.
  double set_cost_giou = 1.0;
  /// Lists the layer and term coefficients consumed by the weighted loss reduction.
  std::vector<CriterionWeight> weights;
};

/// Rebuilds weights for enabled domains across the main, applicable auxiliary and encoder layers.
void populate_default_detection_weights(DetectionConfig& config);
}  // namespace mmltk::backend::models::rfdetr
