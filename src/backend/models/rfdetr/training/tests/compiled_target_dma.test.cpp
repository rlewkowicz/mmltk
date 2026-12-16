#include "src/backend/models/rfdetr/training/detail/compiled_target_dma.h"
#include "src/backend/models/rfdetr/augmentation/compiled_annotation.h"
#include "src/backend/data/catalog/class_catalog.h"
#include "src/backend/data/compiled/compiled_file_layout.h"
#include "src/backend/data/compiled/compiled_tensor_format.h"
#include "src/frameworks/gpu/memory/dma_backing.h"
#include <catch2/catch_test_macros.hpp>
#include <cuda_runtime_api.h>
#include <array>
#include <cstdint>
#include <memory>
#include <vector>
namespace mmltk::backend::models::rfdetr {
namespace {
TEST_CASE("Compiled reducer targets project exact numeric rows, empty masks and occlusion", "[rfdetr][training][compiled_target]") {
 using namespace data;
 const std::array labels{
  PackedInstance{.class_id = 2, .flags = kAnnotationMask, .bbox_x1 = 2, .bbox_y1 = 2, .bbox_x2 = 6, .bbox_y2 = 4, .mask_rle_offset = 0, .mask_rle_pairs = 2},
  PackedInstance{.class_id = 1, .flags = kAnnotationMask, .bbox_x1 = 1, .bbox_y1 = 1, .bbox_x2 = 2, .bbox_y2 = 2, .mask_rle_offset = 0, .mask_rle_pairs = 0},
  PackedInstance{.class_id = 0, .flags = 0, .bbox_x1 = 1, .bbox_y1 = 1, .bbox_x2 = 7, .bbox_y2 = 5, .mask_rle_offset = 0, .mask_rle_pairs = 0}
 };
 const std::array runs{RLEPair{18, 4}, RLEPair{26, 4}};
 const std::array spans{PackedJointSpan{0, 1}, PackedJointSpan{1, 0}, PackedJointSpan{1, 2}};
 const std::array joints{
  PackedKeypoint{3, 3, catalog::KeypointVisibility::Visible}, PackedKeypoint{2, 3, catalog::KeypointVisibility::Visible}, PackedKeypoint{6, 4, catalog::KeypointVisibility::Occluded}
 };
 auto record = catalog::ClassCatalog({"marker", "plain", "point"}).record();
 record.keypoints = std::vector{catalog::ClassKeypointSchema{{"left", "right"}, {{0, 1}}, {1, 0}, {.1, .1}}, catalog::ClassKeypointSchema{}, catalog::ClassKeypointSchema{{"tip"}, {}, {0}, {.2}}};
 const auto table = tensor::encode_semantics(catalog::ClassCatalog(record));
 const auto layout = annotation_layout(labels.size(), runs.size(), joints.size());
 tensor::NumericIdentity identity{};
 identity.source.instances = labels.size();
 identity.source.runs = runs.size();
 identity.source.joints = joints.size();
 identity.source.label_bytes = static_cast<unsigned>(layout.used_bytes);
 constexpr unsigned prefix = tensor::width<tensor::NumericIdentity>();
 std::vector<std::uint8_t> encoded(compiled_align_up(layout.used_bytes + prefix, 4096));
 tensor::encode_targets(identity, {labels, runs, spans, joints}, 4096, encoded);
 struct Results {
  float boxes[12], area[3], joints[18], inverse[18], occlusion[18];
  std::int64_t labels[3], counts[3], masks[3], occluder[3];
  AugmentationSpatialErasure erasures[3];
 };
 std::uint8_t *bytes = nullptr, *semantics = nullptr;
 constexpr unsigned slot = frameworks::gpu::kDmaSlotBytes;
 REQUIRE(cudaMalloc(reinterpret_cast<void**>(&bytes), slot) == cudaSuccess);
 std::unique_ptr<std::uint8_t, decltype(&cudaFree)> storage(bytes, &cudaFree);
 REQUIRE(cudaMalloc(reinterpret_cast<void**>(&semantics), encoded.size() + table.size() + sizeof(Results)) == cudaSuccess);
 std::unique_ptr<std::uint8_t, decltype(&cudaFree)> remainder(semantics, &cudaFree);
 auto* tail = semantics + table.size();
 auto* output = reinterpret_cast<Results*>(tail + encoded.size());
 REQUIRE(cudaMemcpy(bytes, encoded.data(), encoded.size(), cudaMemcpyHostToDevice) == cudaSuccess);
 REQUIRE(cudaMemcpy(semantics, table.data(), table.size(), cudaMemcpyHostToDevice) == cudaSuccess);
 REQUIRE(cudaMemset(output, 0, sizeof(Results)) == cudaSuccess);
 TargetDestination destination{output->boxes, output->area, output->joints, output->inverse, output->occlusion, output->labels, output->counts, output->masks, output->occluder, output->erasures};
 TargetProjection p{};
 p.width = p.height = 8;
 p.words = 1;
 p.joint_capacity = 2;
 auto& source = p.inputs.source;
 source = {
  {.fragments = {bytes}, .bytes = static_cast<unsigned>(prefix + layout.used_bytes), .generation = 1}, prefix, static_cast<unsigned>(prefix + layout.run_offset),
  static_cast<unsigned>(prefix + layout.joint_span_offset), static_cast<unsigned>(prefix + layout.joint_offset), 3, 2, 3
 };
 p.ordinal = labels.size();
 REQUIRE(project_compiled_target(p, destination, nullptr) == cudaErrorInvalidValue);
 for (unsigned row = 0; row < labels.size(); ++row) {
  p.ordinal = row;
  p.row = row;
  REQUIRE(project_compiled_target(p, destination, nullptr) == cudaSuccess);
 }
 Results result{};
 REQUIRE(cudaMemcpy(&result, output, sizeof(result), cudaMemcpyDeviceToHost) == cudaSuccess);
 CHECK(result.labels[0] == 2);
 CHECK(result.labels[1] == 1);
 CHECK(result.area[0] == 8.F);
 CHECK(result.area[1] == 0.F);
 CHECK(result.area[2] == 24.F);
 CHECK(result.masks[2] == 0);
 CHECK(result.boxes[0] == .5F);
 CHECK(result.boxes[1] == .375F);
 CHECK(result.boxes[2] == .5F);
 CHECK(result.boxes[3] == .25F);
 CHECK(result.masks[0] == ((15LL << 18) | (15LL << 26)));
 CHECK(result.masks[1] == 0);
 CHECK(result.counts[0] == 1);
 CHECK(result.counts[1] == 0);
 CHECK(result.counts[2] == 2);
 CHECK(result.joints[0] == .375F);
 CHECK(result.joints[1] == .375F);
 CHECK(result.joints[2] == 2.F);
 CHECK(result.occluder[0] == -1);
 p.row = p.ordinal = 0;
 p.inputs.donor = source;
 p.paste_ordinal = 0;
 p.has_paste = p.changed = p.paste_masked = true;
 p.occluder = 1;
 ++p.inputs.donor.data.generation;
 REQUIRE(project_compiled_target(p, destination, nullptr) == cudaErrorInvalidValue);
 p.inputs.donor = source;
 REQUIRE(project_compiled_target(p, destination, nullptr) == cudaSuccess);
 REQUIRE(cudaMemcpy(&result, output, sizeof(result), cudaMemcpyDeviceToHost) == cudaSuccess);
 CHECK(result.area[0] == 0.F);
 CHECK(result.joints[2] == 1.F);
 CHECK(result.occluder[0] == 1);
 p.has_paste = p.paste_masked = false;
 p.horizontal_flip = true;
 p.forward[0] = p.inverse[0] = -1;
 p.forward[2] = p.inverse[2] = 1;
 p.row = p.ordinal = 2;
 REQUIRE(project_compiled_target(p, destination, nullptr) == cudaErrorInvalidValue);
 auto& semantic = p.inputs.semantics;
 semantic = {{.fragments = {semantics}, .bytes = static_cast<unsigned>(table.size()), .generation = 2}, tensor::semantic_layout, 3};
 REQUIRE(project_compiled_target(p, destination, nullptr) == cudaErrorInvalidValue);
 semantic.data.generation = source.data.generation;
 ++semantic.data.sample;
 REQUIRE(project_compiled_target(p, destination, nullptr) == cudaErrorInvalidValue);
 semantic.data.sample = source.data.sample;
 semantic.data.bytes = static_cast<unsigned>(semantic.layout.class_offset(semantic.classes) - 1);
 REQUIRE(project_compiled_target(p, destination, nullptr) == cudaErrorInvalidValue);
 semantic.data.bytes = static_cast<unsigned>(table.size());
 // Neither a mismatched foreground, an excessive count nor an overflowing
 // offset may redirect a flip into another class or the padded tail.
 for (const auto position : {semantic.layout.foreground, semantic.layout.flip_count, semantic.layout.first_flip}) {
  CAPTURE(position);
  const auto offset = semantic.layout.class_offset(0) + position;
  const std::uint32_t corrupt = UINT32_MAX;
  REQUIRE(cudaMemcpy(semantics + offset, &corrupt, sizeof(corrupt), cudaMemcpyHostToDevice) == cudaSuccess);
  REQUIRE(cudaMemset(output, 0, sizeof(Results)) == cudaSuccess);
  REQUIRE(project_compiled_target(p, destination, nullptr) == cudaSuccess);
  REQUIRE(cudaMemcpy(&result, output, sizeof(result), cudaMemcpyDeviceToHost) == cudaSuccess);
  CHECK(result.joints[14] == 0.F);
  CHECK(result.joints[17] == 0.F);
  REQUIRE(cudaMemcpy(semantics, table.data(), table.size(), cudaMemcpyHostToDevice) == cudaSuccess);
 }
 const auto original = source;
 source.data.bytes = source.joints + sizeof(joints) - 1;
 REQUIRE(project_compiled_target(p, destination, nullptr) == cudaErrorInvalidValue);
 // End the first slot inside a record. The semantic table physically
 // separates the two ranges so a contiguous load cannot satisfy this case.
 for (const auto split : {original.labels + 2U * sizeof(PackedInstance) + 7U, original.spans + 2U * sizeof(PackedJointSpan) + 2U, original.joints + sizeof(PackedKeypoint) + 3U}) {
  CAPTURE(split);
  source = original;
  const auto shift = static_cast<unsigned>(slot - split);
  source.labels += shift;
  source.runs += shift;
  source.spans += shift;
  source.joints += shift;
  source.data.bytes += shift;
  REQUIRE(project_compiled_target(p, destination, nullptr) == cudaErrorInvalidValue);
  source.data.fragments[1] = tail;
  REQUIRE(cudaMemcpy(bytes + shift, encoded.data(), split, cudaMemcpyHostToDevice) == cudaSuccess);
  REQUIRE(cudaMemcpy(tail, encoded.data() + split, encoded.size() - split, cudaMemcpyHostToDevice) == cudaSuccess);
  REQUIRE(cudaMemset(output, 0, sizeof(Results)) == cudaSuccess);
  REQUIRE(project_compiled_target(p, destination, nullptr) == cudaSuccess);
  REQUIRE(cudaMemcpy(&result, output, sizeof(result), cudaMemcpyDeviceToHost) == cudaSuccess);
  CHECK(result.area[2] == 24.F);
  CHECK(result.counts[2] == 2);
  CHECK(result.joints[12] == .25F);
  CHECK(result.joints[13] == .5F);
  CHECK(result.joints[14] == 1.F);
  CHECK(result.joints[15] == .75F);
  CHECK(result.joints[16] == .375F);
  CHECK(result.joints[17] == 2.F);
 }
 source = original;
 p.inputs.donor = original;
 p.paste_ordinal = 2;
 p.use_donor();
 REQUIRE(project_compiled_target(p, destination, nullptr) == cudaSuccess);
 REQUIRE(cudaMemcpy(&result, output, sizeof(result), cudaMemcpyDeviceToHost) == cudaSuccess);
 CHECK(result.joints[12] == .25F);
 CHECK(result.joints[13] == .375F);
 CHECK(result.joints[14] == 2.F);
 CHECK(result.joints[17] == 1.F);
 const PackedJointSpan invalid{UINT32_MAX, 2};
 REQUIRE(cudaMemcpy(bytes + source.spans + 2 * sizeof(PackedJointSpan), &invalid, sizeof(invalid), cudaMemcpyHostToDevice) == cudaSuccess);
 REQUIRE(project_compiled_target(p, destination, nullptr) == cudaSuccess);
 REQUIRE(cudaMemcpy(&result, output, sizeof(result), cudaMemcpyDeviceToHost) == cudaSuccess);
 CHECK(result.counts[2] == 0);
}
}  // namespace
}  // namespace mmltk::backend::models::rfdetr
