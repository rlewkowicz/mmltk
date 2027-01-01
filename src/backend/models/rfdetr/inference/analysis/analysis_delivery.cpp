#include "analysis_delivery.h"
#include "prediction/prediction_count.h"
#include "backend/models/rfdetr/core/sample_output.h"
#include "common/math/checked_arithmetic.h"
#include <ATen/ops/index_select.h>
#include <cuda_runtime_api.h>
#include "backend/models/rfdetr/core/postprocess.h"
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string>

namespace mmltk::backend::models::rfdetr {
/// Runtime analysis storage, ranking and command stream interfaces.
namespace runtime = mmltk::backend::ml::runtime;

namespace {
/// Caller-owned annotation planes receiving selected predictions.
using Storage = runtime::AnalysisAnnotationStorage;

/// When joint storage is requested, checks capacity and writes offset coordinates, confidence and
/// covariance, assigning zero confidence and NaN covariance to inactive joints.
void write_analysis_keypoints(const PostprocessedSelection& selected, Storage& annotation) {
  if (!selected.keypoints)
    return;
  const auto& source = *selected.keypoints;
  const auto count = source.size(1), joints = source.size(2);
  if (!annotation.keypoint_capacity)
    return;  // Semantic-only delivery retains the selected native packet.
  if (source.size(0) != 1 || annotation.keypoint_capacity != joints || count <= 0 ||
      count > std::numeric_limits<std::uint32_t>::max() ||
      annotation.value_capacity < static_cast<std::size_t>(count))
    throw std::invalid_argument(
        "analysis keypoint storage disagrees with admitted schema/capacity");
  const runtime::AnalysisOutputCapacity capacity{static_cast<std::uint32_t>(count),
                                                 annotation.keypoint_capacity};
  const auto points_plane = runtime::analysis_plane_rule<^^Storage::keypoints>.describe(capacity);
  if (points_plane.capacity_bytes > kMaximumPredictionTensorBytes ||
      !annotation.keypoints.covers(points_plane, runtime::AnalysisExtent::Prefix) ||
      !annotation.keypoint_counts.covers(
          runtime::analysis_plane_rule<^^Storage::keypoint_counts>.describe(capacity),
          runtime::AnalysisExtent::Prefix))
    throw std::invalid_argument(
        "analysis keypoint storage disagrees with admitted schema/capacity");
  /// Selects coordinates and confidence inputs from the model's keypoint prediction packet.
  using Packet = KeypointPredictionPacket;
  /// Selects the reflected destination channels for analysis keypoint coordinates, confidence and
  /// uncertainty.
  using Product = ReflectedTensorPacket<runtime::AnalysisKeypoint>;
  static_assert(Product::size == runtime::kAnalysisKeypointChannels);
  auto destination =
      torch::from_blob(reinterpret_cast<void*>(annotation.keypoints.address),
                       {count, joints, static_cast<int64_t>(Product::size)}, source.options());
  const auto points = source[0];
  Product::select<^^runtime::AnalysisKeypoint::x>(destination, -1)
      .copy_(Packet::select<^^KeypointPrediction::x>(points, -1) + annotation.source_region.x);
  Product::select<^^runtime::AnalysisKeypoint::y>(destination, -1)
      .copy_(Packet::select<^^KeypointPrediction::y>(points, -1) + annotation.source_region.y);
  const auto counts = selected.keypoint_counts[0];
  const auto active = torch::arange(joints, counts.options()).unsqueeze(0).lt(counts.unsqueeze(-1));
  Product::select<^^runtime::AnalysisKeypoint::confidence>(destination, -1)
      .copy_(Packet::select<^^KeypointPrediction::findable_logit>(points, -1)
                 .sigmoid()
                 .masked_fill(~active, 0));
  // Match pinned upstream's double-precision inversion before the float product.
  const auto a =
      Packet::select<^^KeypointPrediction::log_l11>(points, -1).to(torch::kFloat64).exp();
  const auto b = Packet::select<^^KeypointPrediction::l21>(points, -1).to(torch::kFloat64);
  const auto c =
      Packet::select<^^KeypointPrediction::log_l22>(points, -1).to(torch::kFloat64).exp();
  const auto inv_det = 1.0 / (a.square() * c.square());
  const auto xx = ((b.square() + c.square()) * inv_det);
  const auto xy = (-a * b * inv_det + 0.0);
  const auto yy = (a.square() * inv_det);
  const auto valid = active & torch::isfinite(a) & torch::isfinite(b) & torch::isfinite(c) &
                     torch::isfinite(xx) & torch::isfinite(xy) & torch::isfinite(yy);
  const auto nan = std::numeric_limits<float>::quiet_NaN();
  Product::select<^^runtime::AnalysisKeypoint::covariance_xx>(destination, -1)
      .copy_(xx.masked_fill(~valid, nan));
  Product::select<^^runtime::AnalysisKeypoint::covariance_xy>(destination, -1)
      .copy_(xy.masked_fill(~valid, nan));
  Product::select<^^runtime::AnalysisKeypoint::covariance_yy>(destination, -1)
      .copy_(yy.masked_fill(~valid, nan));
  torch::from_blob(reinterpret_cast<void*>(annotation.keypoint_counts.address), {count},
                   counts.options())
      .copy_(counts);
  annotation.keypoints_available = true;
}

/// Writes source-sized byte masks or selected model-resolution floating logits, rejecting
/// incompatible output geometry or capacity.
void write_analysis_masks(const PostprocessedSelection& selected, Storage& output,
                          std::uint32_t count) {
  const auto& logits = *selected.mask_logits;
  const bool dense = output.masks.element_type == runtime::AnalysisElementType::Uint8;
  const auto width = dense ? output.source_region.width
                           : mmltk::common::math::checked_cast<std::uint32_t>(logits.size(3),
                                                                              "invalid mask width");
  const auto height = dense ? output.source_region.height
                            : mmltk::common::math::checked_cast<std::uint32_t>(
                                  logits.size(2), "invalid mask height");
  const runtime::AnalysisOutputCapacity needed{count, 0, width, height, output.masks.element_type};
  const auto plane = runtime::analysis_plane_rule<^^Storage::masks>.describe(needed);
  if (plane.capacity_bytes > kMaximumPredictionTensorBytes ||
      !output.masks.covers(plane, runtime::AnalysisExtent::Prefix) ||
      (dense && output.masks.shape.extents[0] < output.value_capacity))
    throw std::invalid_argument("RF-DETR mask storage has wrong type, geometry or capacity");
  const auto scalar = dense ? at::kByte
                      : output.masks.element_type == runtime::AnalysisElementType::Float16
                          ? at::kHalf
                          : at::kFloat;
  auto target = torch::from_blob(reinterpret_cast<void*>(output.masks.address),
                                 {count, height, width}, logits.options().dtype(scalar));
  if (dense) {
    target.copy_(materialize_selected_masks(logits, selected.query_indices, height, width)[0]);
  } else {
    const auto queries = selected.query_indices.flatten();
    if (scalar == logits.scalar_type())
      at::index_select_out(target, logits.squeeze(0), 0, queries);
    else if (c10::elementSize(scalar) < c10::elementSize(logits.scalar_type()) &&
             queries.numel() > logits.size(1)) {
      // Query/class selection can repeat rows. Narrow the bounded source before
      // gathering so an FP32 temporary cannot exceed the admitted FP16 plane.
      at::index_select_out(target, logits.squeeze(0).to(scalar), 0, queries);
    } else
      target.copy_(logits.squeeze(0).index_select(0, queries));
  }
  output.masks_available = true;
}
}  // namespace

void reset_analysis_output(Storage& output, const ResolvedClassLayout& layout) noexcept {
  output.count.Reset();
  if (output.ranking)
    output.ranking.emplace();
  output.proposals_available = false;
  output.class_catalog = layout.catalog();
  output.class_domain = layout.domain();
  output.masks_available = false;
  output.keypoints_available = false;
}

void validate_analysis_output(const Storage& output, std::size_t candidates) {
  if (candidates == 0)
    return;
  const runtime::AnalysisOutputCapacity needed{mmltk::common::math::checked_cast<std::uint32_t>(
      candidates, "invalid RF-DETR output capacity")};
  runtime::visit_analysis_planes(output, [&]<std::meta::info Member>(
                                             runtime::AnalysisPlaneRule rule,
                                             const runtime::AnalysisDeviceBuffer& plane) {
    if constexpr (runtime::analysis_plane_rule<Member>.head ==
                      runtime::AnalysisPlaneHead::Required ||
                  runtime::analysis_plane_rule<Member>.head == runtime::AnalysisPlaneHead::Colors) {
      if (rule.head == runtime::AnalysisPlaneHead::Colors && !plane.address)
        return;
      if (!plane.covers(rule.describe(needed), runtime::AnalysisExtent::Prefix))
        throw std::invalid_argument(std::string("RF-DETR incompatible annotation plane: ") +
                                    std::define_static_string(std::meta::identifier_of(Member)));
    }
  });
}

void prepare_analysis_output(Storage& output, const ResolvedClassLayout& layout,
                             std::size_t candidates) {
  reset_analysis_output(output, layout);
  validate_analysis_output(output, candidates);
}

void describe_analysis_source(runtime::AnalysisRankingWork& ranking, std::string_view provider,
                              at::ScalarType scalar, std::uint32_t resolution, bool masks,
                              bool keypoints, std::string_view precision) {
  ranking.provider = provider;
  ranking.input_scalar = c10::toString(scalar);
  ranking.input_resolution = resolution;
  ranking.admitted_masks = masks;
  ranking.admitted_keypoints = keypoints;
  ranking.precision = precision;
}

void deliver_analysis_output(const PostprocessedSelection& selected,
                             const ResolvedClassLayout& layout, Storage& output,
                             runtime::BorrowedCommandStream stream, PredictionCountStorage& counts,
                             std::size_t image, bool defer_masks, float confidence_threshold,
                             CountReadback readback) {
  const auto count = mmltk::common::math::checked_cast<std::uint32_t>(
      selected.scores.size(1), "invalid RF-DETR selection count");
  if (!count)
    return;
  auto survivors = selected.counts;
  if (confidence_threshold > 0.0F)
    survivors = torch::minimum(
        survivors, (selected.scores >= confidence_threshold).sum(1).to(survivors.options()));
  counts.Publish(image, survivors, output, readback);
  const auto write = [&]<std::meta::info Member>(const torch::Tensor& values) {
    auto options = values.options().dtype(prediction_plane_scalar<Member>);
    torch::from_blob(reinterpret_cast<void*>(output.[:Member:].address), values.sizes(), options)
        .copy_(values);
  };
  if (output.proposals_xyxy.address) {
    if (!selected.proposals.defined() ||
        !output.proposals_xyxy.covers(
            runtime::analysis_plane_rule<^^Storage::proposals_xyxy>.describe({count}),
            runtime::AnalysisExtent::Prefix))
      throw std::invalid_argument("RF-DETR proposal storage differs from selected output");
    write.template operator()<^^Storage::proposals_xyxy>(selected.proposals[0]);
    output.proposals_available = true;
  }
  visit_required_prediction_planes([&]<auto member> {
    constexpr auto tensor = prediction_plane_tensor(member);
    write.template operator()<member>(selected.[:tensor:][0]);
  });
  write_analysis_keypoints(selected, output);
  if (output.colors_rgb.address)
    build_instance_colors_async(
        reinterpret_cast<const std::int32_t*>(output.class_references.address), count,
        static_cast<int>(layout.semantic() ? layout.catalog()->size() : layout.output_width()),
        reinterpret_cast<std::uint8_t*>(output.colors_rgb.address),
        stream.native_handle ? reinterpret_cast<cudaStream_t>(stream.native_handle)
                             : cudaStreamLegacy);
  if (!defer_masks && output.masks.address && selected.mask_logits)
    write_analysis_masks(selected, output, count);
}
}  // namespace mmltk::backend::models::rfdetr
