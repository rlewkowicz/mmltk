#include "detail/gallery_descriptor_storage.h"
#include "controller/subsystems/explore/explore_algorithm.h"
#include "backend/data/compiled/compiled_format.h"
#include <algorithm>
#include <optional>
#include "backend/data/loading/compiled_slice.h"
#include "backend/data/catalog/class_catalog.h"
#include "backend/data/loading/compiled_source_reader.h"
#include "backend/data/mask_run.h"
#include <cstddef>
#include <cstdint>
#include <cuda_runtime_api.h>
#include "backend/models/rfdetr/augmentation/compiled_annotation.h"
#include "backend/imaging/explore/detail/explore_render_cuda_abi.h"
#include "controller/presentation/runtime/visual_diagnostics.h"
#include "detail/gallery_host_allocations.h"
#include "detail/gallery_payload.h"
#include <stdexcept>
import mmltk.backend.imaging.explore.explore_render_core;

namespace mmltk::controller::explore_detail {
/// Provides renderer descriptor definitions and numeric GPU projection operations.
namespace explore = mmltk::backend::imaging::explore;
/// Names compiled annotation sources and catalog records used during descriptor preparation.
namespace data = mmltk::backend::data;

GalleryDescriptorStorage::GalleryDescriptorStorage() {
  storage_.Bind(host_allocations_.api());
}

GalleryDescriptorStorage::~GalleryDescriptorStorage() = default;

void GalleryDescriptorStorage::PrepareDescriptors(
    const std::size_t cards, const std::size_t annotations, const std::size_t rle,
    const std::size_t classes, const std::size_t tiles, VisualDiagnosticSink diagnostics,
    int device, std::uint64_t generation, const std::size_t joints,
    const data::catalog::ClassCatalog& catalog) {
  if (descriptors_pending_)
    throw std::logic_error("Explore descriptor staging was not settled before output publication");
  DescriptorLayout layout;
  layout.cards.count = cards;
  layout.annotations.count = annotations;
  layout.rle.count = rle;
  layout.joints.count = joints;
  if (joints > explore::kExploreRenderJointCapacity || classes != catalog.size())
    throw std::length_error("Explore joint or catalog capacity exceeded");
  for (std::size_t category = 0; category < classes; ++category) {
    const auto count = catalog.keypoints(category).skeleton.size();
    class_edges_[category] = {layout.edges.count, count};
    layout.edges.count += count;
  }
  layout.classes.count = classes;
  layout.tiles.count = tiles;
  const auto bytes = layout.Place();
  auto& buffers = storage_.buffers_;
  ensure_gallery_buffer(buffers.descriptors_, std::max<std::size_t>(bytes, 1U),
                        "Explore pinned descriptor staging allocation failed", diagnostics, device,
                        generation);
  const auto prepare = [&](const auto& field, const char* failure) {
    ensure_gallery_buffer(field.buffer(buffers), std::max<std::size_t>(field.bytes(), 1U), failure,
                          diagnostics, device, generation);
  };
  prepare(layout.cards, "Explore card descriptor high-water allocation failed");
  prepare(layout.annotations, "Explore annotation descriptor high-water allocation failed");
  prepare(layout.rle, "Explore RLE descriptor high-water allocation failed");
  prepare(layout.classes, "Explore class descriptor high-water allocation failed");
  prepare(layout.tiles, "Explore tile descriptor high-water allocation failed");
  prepare(layout.joints, "Explore joint descriptor allocation failed");
  prepare(layout.edges, "Explore skeleton edge allocation failed");
  for (std::size_t category = 0; category < classes; ++category) {
    auto offset = class_edges_[category].offset;
    for (const auto& edge : catalog.keypoints(category).skeleton)
      layout.edges.Store(buffers, offset++, {edge.first, edge.second});
  }
  descriptor_layout_ = layout;
}

void GalleryDescriptorStorage::ProjectNumeric(data::CompiledSourceReader& reader,
                                              cudaStream_t stream, const ExploreDemandCheck& demand,
                                              std::uint64_t generation) {
  auto& buffers = storage_.buffers_;
  const auto& layout = descriptor_layout_;
  bool need_edges = layout.edges.count != 0;
  for (std::size_t index = 0; index < layout.cards.count; ++index) {
    if (!demand(generation))
      return;
    const auto card = layout.cards.Load(buffers, index);
    if (card.placeholder || !card.annotation_count)
      continue;
    const bool flip = card.flip && layout.joints.count;
    const auto donor = card.has_paste ? std::optional{card.donor_index} : std::nullopt;
    reader.annotations(
        card.compiled_index, donor, flip || need_edges, stream,
        [&](const data::AnnotationSlices& inputs) {
          mmltk::backend::models::rfdetr::TargetProjection base{.inputs = inputs};
          base.width = static_cast<int>(card.source_width);
          base.height = static_cast<int>(card.source_height);
          base.changed = card.transformed;
          base.erasure = card.erasure;
          base.horizontal_flip = flip;
          std::ranges::copy(card.forward, base.forward);
          if (card.has_paste) {
            base.has_paste = true;
            base.paste_masked = card.paste_masked;
            base.paste_ordinal = card.donor_ordinal;
            std::ranges::copy(card.paste_inverse, base.paste_inverse);
          }
          if (need_edges) {
            for (unsigned category = 0; category < layout.classes.count; ++category) {
              const auto edges = class_edges_[category];
              if (!edges.count)
                continue;
              auto* destination = layout.edges.data(buffers) + edges.offset;
              ensure_gallery_cuda(explore::detail::project_compiled_edges_cuda(
                                      inputs.semantics, category,
                                      static_cast<unsigned>(edges.count), destination, stream),
                                  "Explore skeleton projection failed");
            }
            need_edges = false;
          }
          for (unsigned selected = 0; selected < card.annotation_count; ++selected) {
            if (!demand(generation))
              return;
            const auto row = card.annotation_offset + selected;
            const auto record = layout.annotations.Load(buffers, row);
            auto p = base;
            p.ordinal = record.source_ordinal;
            p.occluder = record.occluder_index;
            p.joint_capacity = record.joint_count;
            if (record.donor)
              p.use_donor();
            else
              std::ranges::copy(record.inverse, p.inverse);
            explore::detail::CompiledAnnotationOutput output{layout.annotations.data(buffers) + row,
                                                             layout.rle.data(buffers),
                                                             layout.joints.data(buffers),
                                                             record.card_index,
                                                             record.rle_offset,
                                                             record.rle_count,
                                                             record.joint_offset};
            ensure_gallery_cuda(
                explore::detail::project_compiled_annotation_cuda(p, output, stream),
                "Explore numeric projection failed");
          }
        },
        demand.token(generation));
  }
}

void GalleryDescriptorStorage::UploadDescriptors(const cudaStream_t stream,
                                                 const bool upload_classes,
                                                 const ExploreDemandCheck& demand,
                                                 std::uint64_t generation, bool direct) {
  auto& buffers = storage_.buffers_;
  const auto& layout = descriptor_layout_;
  const auto upload = [&](const auto& field) {
    const auto bytes = field.bytes();
    if (!demand(generation) || !bytes)
      return;
    const auto* source = field.Pinned(buffers);
    ensure_gallery_cuda(
        cudaMemcpyAsync(field.data(buffers), source, bytes, cudaMemcpyHostToDevice, stream),
        "Explore pinned descriptor upload failed");
  };
  upload(layout.cards);
  if (!direct) {
    upload(layout.annotations);
    upload(layout.rle);
    upload(layout.joints);
    upload(layout.edges);
  }
  if (upload_classes) {
    for (std::size_t category = 0; category < layout.classes.count; ++category) {
      auto value = layout.classes.Load(buffers, category);
      value.edge_offset = static_cast<std::uint32_t>(class_edges_[category].offset);
      value.edge_count = static_cast<std::uint32_t>(class_edges_[category].count);
      layout.classes.Store(buffers, category, value);
    }
    upload(layout.classes);
  }
  upload(layout.tiles);
}
}  // namespace mmltk::controller::explore_detail
