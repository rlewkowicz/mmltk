#include "input/detail/compiled_target_dma.h"
#include "backend/models/rfdetr/augmentation/compiled_annotation.h"
#include "backend/data/catalog/class_catalog.h"
#include "backend/data/compiled/compiled_file_layout.h"
#include "backend/data/compiled/compiled_tensor_format.h"
#include "frameworks/gpu/memory/dma_backing.h"
#include "test_support/gpu/cuda_test_utils.hpp"
#include <catch2/catch_test_macros.hpp>
#include <cuda_runtime_api.h>
#include "pch_std.h"

namespace mmltk::backend::models::rfdetr {
namespace {
TEST_CASE("Compiled reducer targets project exact numeric rows, empty masks and occlusion",
          "[rfdetr][training][compiled_target]") {
  using namespace data;
  const auto device = mmltk::testsupport::configured_cuda_test_device();
  REQUIRE(mmltk::testsupport::checked_cuda_device_count() > device);
  INFO(mmltk::testsupport::select_cuda_test_device(device));
  const std::array labels{PackedInstance{.class_id = 2,
                                         .flags = kAnnotationMask,
                                         .bbox_x1 = 2,
                                         .bbox_y1 = 2,
                                         .bbox_x2 = 6,
                                         .bbox_y2 = 4,
                                         .mask_rle_offset = 0,
                                         .mask_rle_pairs = 2},
                          PackedInstance{.class_id = 1,
                                         .flags = kAnnotationMask,
                                         .bbox_x1 = 1,
                                         .bbox_y1 = 1,
                                         .bbox_x2 = 2,
                                         .bbox_y2 = 2,
                                         .mask_rle_offset = 0,
                                         .mask_rle_pairs = 0},
                          PackedInstance{.class_id = 0,
                                         .flags = 0,
                                         .bbox_x1 = 1,
                                         .bbox_y1 = 1,
                                         .bbox_x2 = 7,
                                         .bbox_y2 = 5,
                                         .mask_rle_offset = 0,
                                         .mask_rle_pairs = 0}};
  const std::array runs{RLEPair{18, 4}, RLEPair{26, 4}};
  const std::array spans{PackedJointSpan{0, 1}, PackedJointSpan{1, 0}, PackedJointSpan{1, 2}};
  const std::array joints{PackedKeypoint{3, 3, catalog::KeypointVisibility::Visible},
                          PackedKeypoint{2, 3, catalog::KeypointVisibility::Visible},
                          PackedKeypoint{6, 4, catalog::KeypointVisibility::Occluded}};
  auto record = catalog::ClassCatalog({"marker", "plain", "point"}).record();
  record.keypoints = std::vector{
    catalog::ClassKeypointSchema{{"left", "right"}, {{0, 1}}, {1, 0}, {.1, .1}},
    catalog::ClassKeypointSchema{}, catalog::ClassKeypointSchema{{"tip"}, {}, {0}, {.2}}};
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
    TargetProjectionScratch scratch;
  };

  std::uint8_t *bytes = nullptr, *semantics = nullptr;
  constexpr unsigned slot = frameworks::gpu::kDmaSlotBytes;
  MMLTK_REQUIRE_CUDA(cudaMalloc(reinterpret_cast<void**>(&bytes), slot));
  std::unique_ptr<std::uint8_t, decltype(&cudaFree)> storage(bytes, &cudaFree);
  MMLTK_REQUIRE_CUDA(cudaMalloc(reinterpret_cast<void**>(&semantics),
                                encoded.size() + table.size() + sizeof(Results)));
  std::unique_ptr<std::uint8_t, decltype(&cudaFree)> remainder(semantics, &cudaFree);
  auto* tail = semantics + table.size();
  auto* output = reinterpret_cast<Results*>(tail + encoded.size());
  MMLTK_REQUIRE_CUDA(cudaMemcpy(bytes, encoded.data(), encoded.size(), cudaMemcpyHostToDevice));
  MMLTK_REQUIRE_CUDA(cudaMemcpy(semantics, table.data(), table.size(), cudaMemcpyHostToDevice));
  MMLTK_REQUIRE_CUDA(cudaMemset(output, 0, sizeof(Results)));
  TargetDestination destination{output->boxes,    output->area,      output->joints,
                                output->inverse,  output->occlusion, output->labels,
                                output->counts,   output->masks,     output->occluder,
                                output->erasures, &output->scratch};
  TargetProjection p{};
  p.width = p.height = 8;
  p.words = 1;
  p.joint_capacity = 2;
  auto& source = p.inputs.source;
  source = {{.fragments = {bytes},
             .bytes = static_cast<unsigned>(prefix + layout.used_bytes),
             .generation = 1},
            prefix,
            static_cast<unsigned>(prefix + layout.run_offset),
            static_cast<unsigned>(prefix + layout.joint_span_offset),
            static_cast<unsigned>(prefix + layout.joint_offset),
            3,
            2,
            3};
  p.ordinal = labels.size();
  REQUIRE(project_compiled_target(p, destination, nullptr) == cudaErrorInvalidValue);
  for (unsigned row = 0; row < labels.size(); ++row) {
    p.ordinal = row;
    p.row = row;
    REQUIRE(project_compiled_target(p, destination, nullptr) == cudaSuccess);
  }
  Results result{};
  const auto project_and_read = [&](bool clear = false) {
    if (clear)
      MMLTK_REQUIRE_CUDA(cudaMemset(output, 0, sizeof(Results)));
    REQUIRE(project_compiled_target(p, destination, nullptr) == cudaSuccess);
    MMLTK_REQUIRE_CUDA(cudaMemcpy(&result, output, sizeof(result), cudaMemcpyDeviceToHost));
  };
  MMLTK_REQUIRE_CUDA(cudaMemcpy(&result, output, sizeof(result), cudaMemcpyDeviceToHost));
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
  CHECK(result.boxes[8] == .5F);
  CHECK(result.boxes[9] == .375F);
  CHECK(result.boxes[10] == .75F);
  CHECK(result.boxes[11] == .5F);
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
  project_and_read();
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
  semantic = {
    {.fragments = {semantics}, .bytes = static_cast<unsigned>(table.size()), .generation = 2},
    tensor::semantic_layout,
    3};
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
  for (const auto position :
       {semantic.layout.foreground, semantic.layout.flip_count, semantic.layout.first_flip}) {
    CAPTURE(position);
    const auto offset = semantic.layout.class_offset(0) + position;
    const std::uint32_t corrupt = UINT32_MAX;
    MMLTK_REQUIRE_CUDA(
        cudaMemcpy(semantics + offset, &corrupt, sizeof(corrupt), cudaMemcpyHostToDevice));
    project_and_read(true);
    CHECK(result.joints[14] == 0.F);
    CHECK(result.joints[17] == 0.F);
    MMLTK_REQUIRE_CUDA(cudaMemcpy(semantics, table.data(), table.size(), cudaMemcpyHostToDevice));
  }
  const auto original = source;
  source.data.bytes = source.joints + sizeof(joints) - 1;
  REQUIRE(project_compiled_target(p, destination, nullptr) == cudaErrorInvalidValue);
  // End the first slot inside a record. The semantic table physically
  // separates the two ranges so a contiguous load cannot satisfy this case.
  for (const auto split : {original.labels + 2U * sizeof(PackedInstance) + 7U,
                           original.spans + 2U * sizeof(PackedJointSpan) + 2U,
                           original.joints + sizeof(PackedKeypoint) + 3U}) {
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
    MMLTK_REQUIRE_CUDA(cudaMemcpy(bytes + shift, encoded.data(), split, cudaMemcpyHostToDevice));
    MMLTK_REQUIRE_CUDA(
        cudaMemcpy(tail, encoded.data() + split, encoded.size() - split, cudaMemcpyHostToDevice));
    project_and_read(true);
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
  project_and_read();
  CHECK(result.joints[12] == .25F);
  CHECK(result.joints[13] == .375F);
  CHECK(result.joints[14] == 2.F);
  CHECK(result.joints[17] == 1.F);
  const PackedJointSpan invalid{UINT32_MAX, 2};
  MMLTK_REQUIRE_CUDA(cudaMemcpy(bytes + source.spans + 2 * sizeof(PackedJointSpan), &invalid,
                                sizeof(invalid), cudaMemcpyHostToDevice));
  project_and_read();
  CHECK(result.counts[2] == 0);
  // Exercise the same numeric projection at the campaign's training geometry.
  // Sources and outputs persist throughout timing; no storage transfer is timed.
  constexpr unsigned extent = 380;
  std::vector<RLEPair> measured_runs;
  for (unsigned y = 120; y < 240; ++y)
    measured_runs.push_back({y * extent + 80, 140});
  const std::array measured_labels{PackedInstance{.class_id = 2,
                                                  .flags = kAnnotationMask,
                                                  .bbox_x1 = 80,
                                                  .bbox_y1 = 120,
                                                  .bbox_x2 = 220,
                                                  .bbox_y2 = 240,
                                                  .mask_rle_offset = 0,
                                                  .mask_rle_pairs = 120}};
  const auto measured_layout = annotation_layout(1, measured_runs.size(), 0);
  tensor::NumericIdentity measured_identity{};
  measured_identity.source.instances = 1;
  measured_identity.source.runs = static_cast<unsigned>(measured_runs.size());
  measured_identity.source.label_bytes = static_cast<unsigned>(measured_layout.used_bytes);
  encoded.resize(compiled_align_up(measured_layout.used_bytes + prefix, 4096));
  tensor::encode_targets(measured_identity, {measured_labels, measured_runs, {}, {}}, 4096,
                         encoded);
  MMLTK_REQUIRE_CUDA(cudaMemcpy(bytes, encoded.data(), encoded.size(), cudaMemcpyHostToDevice));
  p = {};
  p.width = p.height = extent;
  p.words = (extent * extent + 63) / 64;
  p.inputs.source = {{.fragments = {bytes},
                      .bytes = static_cast<unsigned>(prefix + measured_layout.used_bytes),
                      .generation = 1},
                     prefix,
                     static_cast<unsigned>(prefix + measured_layout.run_offset),
                     0,
                     0,
                     1,
                     120,
                     0};
  p.inputs.donor = p.inputs.source;
  p.donor = p.paste_masked = p.changed = true;
  destination.masks = nullptr;
  project_and_read();
  REQUIRE(result.area[0] == 140.F * 120.F);
  const auto x0 = 80.F / extent, x1 = 220.F / extent, y0 = 120.F / extent, y1 = 240.F / extent;
  CHECK(result.boxes[0] == (x0 + x1) * .5F);
  CHECK(result.boxes[1] == (y0 + y1) * .5F);
  CHECK(result.boxes[2] == x1 - x0);
  CHECK(result.boxes[3] == y1 - y0);
  p.donor = false;
  p.has_paste = true;
  project_and_read();
  REQUIRE(result.area[0] == 0.F);
  REQUIRE(result.labels[0] == 2);
  cudaEvent_t begin{}, end{};
  MMLTK_REQUIRE_CUDA(cudaEventCreate(&begin));
  std::unique_ptr<std::remove_pointer_t<cudaEvent_t>, decltype(&cudaEventDestroy)> begin_owner(
      begin, &cudaEventDestroy);
  MMLTK_REQUIRE_CUDA(cudaEventCreate(&end));
  std::unique_ptr<std::remove_pointer_t<cudaEvent_t>, decltype(&cudaEventDestroy)> end_owner(
      end, &cudaEventDestroy);
  for (unsigned i = 0; i < 4; ++i)
    REQUIRE(project_compiled_target(p, destination, nullptr) == cudaSuccess);
  MMLTK_REQUIRE_CUDA(cudaEventRecord(begin));
  constexpr unsigned measured = 32;
  for (unsigned i = 0; i < measured; ++i)
    REQUIRE(project_compiled_target(p, destination, nullptr) == cudaSuccess);
  MMLTK_REQUIRE_CUDA(cudaEventRecord(end));
  MMLTK_REQUIRE_CUDA(cudaEventSynchronize(end));
  float elapsed{};
  MMLTK_REQUIRE_CUDA(cudaEventElapsedTime(&elapsed, begin, end));
  REQUIRE(elapsed > 0.F);
  std::cout << "{\"event\":\"test.compiled_target.timing\",\"device\":" << device
            << ",\"width\":" << extent << ",\"height\":" << extent << ",\"iterations\":" << measured
            << ",\"gpu_ms_per_row\":" << elapsed / measured << "}\n";
  project_and_read();
  CHECK(result.area[0] == 0.F);
  CHECK(result.labels[0] == 2);
}
}  // namespace
}  // namespace mmltk::backend::models::rfdetr
