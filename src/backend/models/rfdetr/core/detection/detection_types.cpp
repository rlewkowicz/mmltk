
#include "detection_types.h"
#include "backend/models/rfdetr/contract/model_config.h"
#include <algorithm>
#include <stdexcept>
#include <string>
#include <utility>
import mmltk.common.logging.profile_utils;

namespace mmltk::backend::models::rfdetr {
PreparedTarget PreparedTargets::image(std::size_t index) const {
  if (index >= batch_size)
    throw std::out_of_range("RF-DETR target image index exceeds batch size");
  if (counts.size() != batch_size || offsets.size() != batch_size)
    throw std::invalid_argument("RF-DETR target metadata does not match batch size");
  const auto offset = offsets[index], count = counts[index];
  const auto available = all_labels.defined() ? all_labels.size(0) : 0;
  if (offset < 0 || offset > available || count < 0 || count > available - offset)
    throw std::invalid_argument("RF-DETR target image range is invalid");
  for (const auto* tensor : {&all_image_ids, &orig_sizes})
    if (tensor->defined() && !std::cmp_equal(tensor->size(0), batch_size))
      throw std::invalid_argument("RF-DETR target image metadata does not match batch size");
  mmltk::common::logging::ScopedProfile profile{"rfdetr.targets.pack_views"};
  const auto position = static_cast<std::int64_t>(index);
  const auto instances = [&](const torch::Tensor& values) {
    return values.defined() ? values.narrow(0, offset, count) : torch::Tensor{};
  };
  const auto size = [&] {
    return orig_sizes.defined() ? orig_sizes.select(0, position) : torch::Tensor{};
  };
  return {
    .image_id = all_image_ids.defined() ? all_image_ids.narrow(0, position, 1) : torch::Tensor{},
    .orig_size = size(),
    .size = size(),
    .boxes = instances(all_boxes),
    .labels = instances(all_labels),
    .area = instances(all_area),
    .iscrowd = instances(all_iscrowd),
    .keypoints = instances(all_keypoints),
    .keypoint_counts = instances(all_keypoint_counts),
  };
}

OutputTensors RfdetrOutputProjection::batch_view(
    const OutputLayer& layer, std::optional<BatchSlice> slice, bool include_masks,
    std::span<const std::uint16_t> keypoints_per_class) {
  OutputTensors result;
  result.keypoints_per_class = keypoints_per_class;
  const auto view = [&](const torch::Tensor& tensor) {
    return slice ? tensor.narrow(0, slice->start, slice->count) : tensor;
  };
  visit(layer, [&]<RfdetrOutputRole Role>(RfdetrOutputPolicy, const auto& source) {
    if constexpr (Role == RfdetrOutputRole::Masks) {
      if (!include_masks)
        return;
    }
    constexpr auto member = detail::kOutputTensorRoleMembers[RfdetrOutputSchema::index<Role>()];
    if constexpr (requires { source.has_value(); }) {
      if (source)
        result.[:member:] = view(*source);
    } else {
      result.[:member:] = view(source);
    }
  });
  return result;
}

void assert_inference_output_dtype(const OutputLayer& output, const at::ScalarType expected_dtype,
                                   const char* context) {
  const auto& pred_logits = output.pred_logits;
  const auto& pred_boxes = output.pred_boxes;
  if (!pred_logits.defined() || !pred_boxes.defined()) {
    throw std::runtime_error(std::string(context) + " returned undefined detection outputs");
  }
  // GroupPose adds its refined keypoint class contribution to the classifier.
  // FP32 reference coordinates promote the joint packet and this sum under AMP.
  const bool promoted_keypoints = expected_dtype != at::kFloat && output.pred_keypoints &&
                                  output.pred_keypoints->defined() &&
                                  output.pred_keypoints->scalar_type() == at::kFloat;
  if (pred_logits.scalar_type() != expected_dtype &&
      !(promoted_keypoints && pred_logits.scalar_type() == at::kFloat)) {
    throw std::runtime_error(std::string(context) + " returned logits of type " +
                             c10::toString(pred_logits.scalar_type()) + "; expected " +
                             c10::toString(expected_dtype) + " or FP32 keypoint promotion");
  }
  const bool valid_box_dtype =
      pred_boxes.scalar_type() == expected_dtype ||
      (expected_dtype != at::kFloat && pred_boxes.scalar_type() == at::kFloat);
  if (!valid_box_dtype) {
    throw std::runtime_error(std::string(context) + " returned boxes of type " +
                             c10::toString(pred_boxes.scalar_type()) + "; expected " +
                             c10::toString(expected_dtype) + " or FP32 refinement");
  }
}

DetectionConfig DetectionConfig::from_model(const NativeRfDetrConfig& model, std::int64_t world,
                                            CompilationMode mode) {
  static_assert([] consteval {
    std::size_t count = 0;
    CriterionSchema::visit_coefficients<NativeRfDetrConfig>(
        [&]<CriterionTerm, std::meta::info Field>(CriterionDomain) {
          static_assert(std::meta::identifier_of(Field).ends_with("_loss_coef"));
          ++count;
        });
    return count == model_config_detail::loss_fields<NativeRfDetrConfig>.size();
  }());
  DetectionConfig result;
  model_config_detail::visit_fields<model_config_detail::members<DetectionConfig>>(
      [&]<std::meta::info Field> {
        if constexpr (Field != ^^DetectionConfig::world_size&& Field !=
                      ^^DetectionConfig::include_masks&& Field !=
                      ^^DetectionConfig::use_jit_traced_loss_ops&& Field !=
                      ^^DetectionConfig::weights) {
          constexpr auto source =
              model_config_detail::field_named<NativeRfDetrConfig>(std::meta::identifier_of(Field));
          /// Names the reflected model field type before detection configuration projection.
          using From = typename[:std::meta::type_of(source):];
          /// Checks that the destination preserves the source type or widens an integer to int64.
          using To = typename[:std::meta::type_of(Field):];
          static_assert(std::is_same_v<From, To> ||
                        (std::is_same_v<From, int> && std::is_same_v<To, std::int64_t>));
          result.[:Field:] = model.[:source:];
        }
      });
  result.world_size = std::max<std::int64_t>(1, world);
  result.include_masks = model.has_masks();
  result.use_jit_traced_loss_ops = mode == CompilationMode::kSelective;
  populate_default_detection_weights(result);
  return result;
}

void populate_default_detection_weights(DetectionConfig& config) {
  config.weights.clear();
  CriterionSchema::visit_coefficients<DetectionConfig>(
      [&]<CriterionTerm Term, std::meta::info Coefficient>(CriterionDomain domain) {
        if (domain == CriterionDomain::Masks && !config.include_masks)
          return;
        if (domain == CriterionDomain::Keypoints && config.keypoints_per_class.empty())
          return;
        config.weights.push_back({{Term}, config.[:Coefficient:]});
      });
  const auto base_weights = config.weights;
  for (std::int64_t layer_index = 0; config.aux_loss && layer_index < config.dec_layers - 1;
       ++layer_index) {
    for (const auto& item : base_weights) {
      config.weights.push_back(
          {{item.key.term, CriterionLayer::auxiliary(static_cast<std::size_t>(layer_index))},
           item.coefficient});
    }
  }
  if (config.two_stage && config.dec_layers > 0) {
    for (const auto& item : base_weights) {
      config.weights.push_back({{item.key.term, CriterionLayer::encoder()}, item.coefficient});
    }
  }
}
}  // namespace mmltk::backend::models::rfdetr
