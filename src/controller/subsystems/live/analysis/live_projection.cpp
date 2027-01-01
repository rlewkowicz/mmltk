#include "live_projection.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include "backend/data/catalog/class_catalog.h"
#include "backend/data/compiled/compiled_image_geometry.h"
#include "backend/data/sample_geometry.h"
#include "backend/imaging/raster/training_sample_image.h"
#include "backend/imaging/resample/image_resize.h"
#include "backend/media/live/analysis/live_analysis_product.h"
#include "backend/media/live/live_decision.h"
#include "backend/media/live/decision/live_detection_completion.h"
#include "backend/media/live/live_sample_budget.h"
#include "backend/media/live/samples/live_training_sample.h"
#include "backend/ml/runtime/analysis_storage.h"
#include "backend/models/rfdetr/contract/learning_profile.h"
#include "controller/contracts/workspace/annotation.h"
#include "controller/contracts/application_boundary.h"
#include "controller/contracts/workspace/workspace.h"
#include "controller/presentation/visual/annotation_palette.h"
#include "controller/presentation/runtime/visual_diagnostics.h"
#include "frameworks/gpu/image/device_context.h"
#include "frameworks/gpu/image/image_types.h"

namespace mmltk::controller {
/// Names the Live analysis vocabulary used for document and metadata projection.
namespace live = backend::media::live;

namespace {
/// Provides the ordered class definitions shared by projected regions.
using LiveCatalog = backend::data::catalog::ClassCatalog;

/// Returns true on first adoption and rejects catalogs with conflicting class order.
bool adopt_catalog(std::shared_ptr<const LiveCatalog>& catalog,
                   const live::LiveAnalysisRegion& region) {
  if (!region.class_catalog)
    return false;
  if (!catalog) {
    catalog = region.class_catalog;
    return true;
  }
  if (catalog != region.class_catalog && !catalog->ordered_equal(*region.class_catalog))
    throw contracts::InvalidIntentError("Live regions disagree on class meaning");
  return false;
}

/// Carries validated class and joint references for one detected instance.
struct LiveJoints {
  /// Borrows the region catalog when the foreground class resolves.
  const LiveCatalog* catalog{};
  /// Points into the catalog only when joint data is available.
  const backend::data::catalog::ClassKeypointSchema* schema{};
  /// Counts keypoints verified against the class schema.
  std::size_t count{};
};

/// Resolves the candidate class and rejects joint counts inconsistent with its schema.
LiveJoints validate_live_joints(const live::LiveAnalysisRegion& region, std::size_t index) {
  const auto category = region.class_references[index];
  const auto* catalog = region.class_catalog.get();
  if (region.class_domain != backend::data::catalog::ClassReferenceDomain::Foreground || !catalog ||
      category < 0 || static_cast<std::size_t>(category) >= catalog->size())
    return {};
  if (!region.keypoints_available)
    return {catalog};
  const auto& schema = catalog->keypoints(category);
  const auto count = region.keypoint_counts[index];
  if (count < 0 || static_cast<std::size_t>(count) != schema.names.size())
    throw contracts::InvalidIntentError("Live joint meaning differs from its class schema");
  return {catalog, &schema, static_cast<std::size_t>(count)};
}

/// Sanitizes joint positions and scores, preserving covariance only when entirely finite.
VisualSkeleton project_live_skeleton(const live::LiveAnalysisRegion& region, std::size_t index,
                                     LiveJoints checked) {
  VisualSkeleton skeleton;
  if (!checked.schema)
    return skeleton;
  skeleton.schema = *checked.schema;
  skeleton.joints.reserve(checked.count);
  for (std::size_t joint = 0; joint < checked.count; ++joint) {
    const auto& point = region.keypoints[index * region.keypoint_capacity + joint];
    VisualKeypoint value{.point = {point.x, point.y}, .confidence = point.confidence};
    value.Sanitize();
    if (std::isfinite(point.covariance_xx) && std::isfinite(point.covariance_xy) &&
        std::isfinite(point.covariance_yy))
      value.covariance = std::array{point.covariance_xx, point.covariance_xy, point.covariance_yy};
    skeleton.joints.push_back(value);
  }
  return skeleton;
}

/// Converts opposing coordinate pairs to floating point annotation corners.
template <class Coordinate>
contracts::AnnotationBox live_box(const std::array<Coordinate, 4>& box) noexcept {
  return {{float(box[0]), float(box[1])}, {float(box[2]), float(box[3])}};
}

/// Expands a region origin and pixel extent into opposing box corners.
contracts::AnnotationBox live_box(VisualRegion bounds) noexcept {
  return {{float(bounds.x), float(bounds.y)},
          {float(bounds.x + bounds.width), float(bounds.y + bounds.height)}};
}

/// Uses the display decision when present and otherwise applies the inclusive confidence threshold.
bool visible_candidate(const live::LiveDecision* decision, const live::LiveAnalysisRegion& region,
                       std::size_t index, float confidence) {
  return decision ? decision->display : region.confidences[index] >= confidence;
}
}  // namespace

std::optional<LiveImageMetadata> project_live_metadata(const VisualFrame& frame,
                                                       const live::LiveAnalysisProduct& analysis,
                                                       live::LiveDisplaySettings display,
                                                       bool complete_decisions) {
  LiveImageMetadata metadata{
    .frame = frame, .analyzed = analysis.analyzed(), .capture_frame = analysis.frame()};
  const auto& decisions = analysis.decisions();
  if (decisions) {
    metadata.view = decisions->view;
    metadata.preview_applied = decisions->preview_applied;
    metadata.decision_revision = decisions->policy->revision;
    metadata.background.assign_range(decisions->Clip());
    metadata.assist_failure = decisions->assist_failure.substr(0, kVisualFailureByteCapacity);
    if (decisions->candidates.size() > contracts::kAnnotationObjectCapacity)
      return std::nullopt;
    metadata.complete_decisions = complete_decisions;
    const auto visible =
        std::ranges::count(decisions->candidates, true, &live::LiveDecision::display);
    metadata.decisions.reserve(complete_decisions ? decisions->candidates.size()
                                                  : static_cast<std::size_t>(visible));
    if (display.labels)
      metadata.labels.reserve(static_cast<std::size_t>(visible) + decisions->authored.size());
  }
  const auto append_label = [&](VisualObjectLabel label) {
    if (metadata.labels.size() == contracts::kAnnotationObjectCapacity)
      throw contracts::InvalidIntentError("Live labels exceed publication capacity");
    metadata.labels.push_back(std::move(label));
  };
  std::shared_ptr<const backend::data::catalog::ClassCatalog> catalog;
  std::size_t ordinal{};
  for (const auto& region : analysis.regions()) {
    if (region.count > contracts::kAnnotationObjectCapacity - ordinal)
      return std::nullopt;
    metadata.region_candidate_counts.push_back(static_cast<std::uint32_t>(region.count));
    adopt_catalog(catalog, region);
    for (std::size_t index = 0; index < region.count; ++index, ++ordinal) {
      const auto* decision = decisions ? &decisions->candidates.at(ordinal) : nullptr;
      if (decision) {
        // Even hidden candidate evidence must be valid. Compact graphics metadata
        // must not turn an invalid native decision into a successful publication.
        if (!std::isfinite(decision->raw) || !std::isfinite(decision->evidence) ||
            !std::isfinite(decision->adjusted) || !std::isfinite(decision->threshold) ||
            (decision->display_box && !std::ranges::all_of(*decision->display_box, [](float value) {
               return std::isfinite(value);
             })))
          return std::nullopt;
        if (complete_decisions || decision->display)
          metadata.decisions.push_back(*decision);
      }
      const auto joints = validate_live_joints(region, index);
      if (!display.labels || !visible_candidate(decision, region, index, display.confidence))
        continue;
      const auto category = region.class_references[index];
      const auto box = region.Instance(index).box;
      VisualObjectLabel label{.box = live_box(box),
                              .class_reference = category,
                              .class_domain = region.class_domain,
                              .confidence = region.confidences[index],
                              .skeleton = project_live_skeleton(region, index, joints)};
      if (joints.catalog) {
        label.name = joints.catalog->names()[category];
        label.color =
            annotation_class_color(static_cast<std::size_t>(category), joints.catalog->size());
      }
      if (decision) {
        if (decision->display_box)
          label.box = live_box(*decision->display_box);
        if (decision->track_id) {
          const auto suffix = " #" + std::to_string(decision->track_id);
          if (label.name.size() + suffix.size() <= 256)
            label.name += suffix;
        }
      }
      append_label(std::move(label));
    }
  }
  if (decisions && ordinal != decisions->candidates.size())
    throw contracts::InvalidIntentError("Live display decisions differ from their candidates");
  if (display.labels && decisions && analysis.completion()->catalog().catalog) {
    const auto& label_catalog = *analysis.completion()->catalog().catalog;
    for (const auto& authored : decisions->authored) {
      if (!authored.HasSupport())
        continue;
      append_label({.box = live_box(authored.mask.bounds),
                    .class_reference = authored.class_reference,
                    .authored = true,
                    .color = annotation_class_color(authored.class_reference, label_catalog.size()),
                    .name = label_catalog.names()[authored.class_reference]});
    }
  }
  return metadata;
}

namespace {
/// Builds the visible scene and retains mask storage for later object lookups.
void build_live_document(VisualDocument& document, const VisualFrame& frame,
                         const live::LiveAnalysisProduct& product, float confidence) {
  std::shared_ptr<const backend::data::catalog::ClassCatalog> catalog;

  /// Couples one retained mask allocation with its placement in the frame.
  struct MaskPlane final {
    /// Locates the mask plane in frame pixels for sampling.
    backend::ml::runtime::AnalysisRegion region;
    /// Keeps the underlying instance masks alive through document reads.
    live::LiveRetainedMasks plane;
  };

  /// Selects an instance within a retained mask allocation.
  struct Mask final {
    /// Indexes the allocation shared by masks from the same crop.
    std::size_t plane;
    /// Selects the object mask within the indexed allocation.
    std::size_t instance;
  };

  /// Owns mask planes and object lookup data captured by the document reader.
  struct MaskSources final {
    /// Retains original crop allocations and separate planes for authored or refined masks.
    std::vector<MaskPlane> planes;
    /// Maps document entries to mask sources without duplicating pixel storage.
    std::vector<Mask> objects;
  };

  auto masks = std::make_shared<MaskSources>();
  const auto& decisions = product.decisions();
  std::size_t candidates{};
  for (const auto& region : product.regions()) {
    if (region.count > contracts::kAnnotationObjectCapacity - candidates)
      throw contracts::InvalidIntentError(
          "Live image metadata exceeds the aggregate publication capacity");
    candidates += region.count;
  }
  const auto capacity = candidates + (decisions ? decisions->authored.size() : 0);
  masks->objects.reserve(capacity);
  masks->planes.reserve(product.regions().size());
  document.scene.objects.reserve(capacity);
  document.mask_bounds.reserve(capacity);
  const auto normalized_bounds =
      [&](backend::ml::runtime::AnalysisRegion area) -> std::array<float, 4> {
    return {float(area.x) / float(frame.extent.width), float(area.y) / float(frame.extent.height),
            float(area.x + area.width) / float(frame.extent.width),
            float(area.y + area.height) / float(frame.extent.height)};
  };
  const auto append_refined = [&](const auto& mask, backend::ml::runtime::AnalysisRegion area) {
    masks->objects.push_back({masks->planes.size(), 0});
    masks->planes.push_back({area, live::LiveRetainedMasks::Binary(
                                       mask, decisions, product.completion()->image().device)});
  };
  std::size_t ordinal{};
  for (const auto& region : product.regions()) {
    if (adopt_catalog(catalog, region))
      document.SetCatalog(*catalog);
    std::optional<std::size_t> original_plane;
    const auto bounds = normalized_bounds(region.source_region);
    const bool foreground =
        region.class_domain == backend::data::catalog::ClassReferenceDomain::Foreground;
    for (std::size_t index = 0; index < region.count; ++index, ++ordinal) {
      const auto* decision = decisions ? decisions->GeometryDecision(ordinal) : nullptr;
      if ((decisions && !decision) || !catalog || !foreground ||
          !visible_candidate(decision, region, index, confidence))
        continue;
      const auto* refinement = decisions ? decisions->Refinement(ordinal) : nullptr;
      if (refinement && !refinement->bounds.valid())
        continue;
      const auto category = region.class_references[index];
      const auto box = region.Instance(index).box;
      contracts::AnnotationObject object{
        .name = contracts::AnnotationText::From("object " +
                                                std::to_string(document.scene.objects.size() + 1U)),
        .box = refinement ? live_box(refinement->bounds) : live_box(box)};
      object.category = static_cast<std::uint16_t>(category);
      object.mask.present = refinement || region.masks_available;
      const auto joints =
          project_live_skeleton(region, index, validate_live_joints(region, index)).Annotations();
      if (refinement) {
        const backend::ml::runtime::AnalysisRegion area{
          refinement->area.x, refinement->area.y, refinement->area.width, refinement->area.height};
        document.AppendSourceObject(std::move(object), normalized_bounds(area), joints);
        append_refined(*refinement, area);
      } else {
        document.AppendSourceObject(std::move(object), bounds, joints);
        if (!original_plane) {
          original_plane = masks->planes.size();
          masks->planes.push_back({region.source_region, region.masks});
        }
        masks->objects.push_back({*original_plane, index});
      }
    }
  }
  if (decisions && product.completion()->catalog().catalog) {
    if (!catalog) {
      catalog = product.completion()->catalog().catalog;
      document.SetCatalog(*catalog);
    }
    for (const auto& authored : decisions->authored) {
      if (!authored.HasSupport())
        continue;
      const auto& mask = authored.mask;
      const auto a = mask.area;
      contracts::AnnotationObject object{
        .name = contracts::AnnotationText::From("layer " + std::to_string(authored.layer.value)),
        .box = live_box(mask.bounds)};
      object.category = static_cast<std::uint16_t>(authored.class_reference);
      object.mask.present = true;
      const backend::ml::runtime::AnalysisRegion area{a.x, a.y, a.width, a.height};
      document.AppendSourceObject(std::move(object), normalized_bounds(area), {});
      append_refined(mask, area);
    }
  }
  if (!catalog)
    document.scene.categories.push_back({.value = "object"});
  document.scene.palette = annotation_class_palette(document.scene.categories.size());
  document.read_mask = [masks, extent = frame.extent](
                           std::size_t index,
                           VisualDocument::MaskScratch& scratch) -> VisualDocument::MaskSampler {
    if (index >= masks->objects.size())
      return {};
    const auto& mask = masks->objects[index];
    const auto& plane = masks->planes[mask.plane];
    auto pixels = plane.plane.Read(mask.instance, scratch);
    if (!pixels.data)
      return {};
    return [pixels, area = plane.region, extent](float x, float y) {
      const auto px = std::floor(x * float(extent.width)) - float(area.x),
                 py = std::floor(y * float(extent.height)) - float(area.y);
      return px >= 0 && py >= 0 && px < float(area.width) && py < float(area.height) &&
             pixels.contains(static_cast<unsigned>(px), static_cast<unsigned>(py), area.width,
                             area.height);
    };
  };
}
}  // namespace

LiveDocumentState::LiveDocumentState(const VisualFrame& frame)
    : document_(std::make_shared<VisualDocument>()) {
  document_->BindResource(contracts::WorkspaceResource::From("live://frame", frame.revision));
  facts_ = document_->facts();
}

std::shared_ptr<const VisualDocument> LiveDocumentState::Read(
    const VisualFrame& frame, const live::LiveAnalysisProduct& product, float confidence) {
  std::lock_guard lock(mutex_);
  if (!complete_) {
    // Put all fallible work into local storage before exposing the scene. The
    // existing document identity remains stable even if materialization fails.
    VisualDocument contents;
    contents.scene.document = facts_.resource;
    build_live_document(contents, frame, product, confidence);
    document_->scene = std::move(contents.scene);
    document_->read_mask = std::move(contents.read_mask);
    document_->mask_bounds = std::move(contents.mask_bounds);
    complete_ = true;
  }
  return document_;
}

live::LiveCropProfile learning_crop_profile(VisualExtent extent) {
  if (const auto* profile =
          backend::models::rfdetr::find_learning_profile(extent.width, extent.height))
    return {profile->key, profile->classes};
  return {};
}

VisualTrainingDocument refine_document(const live::LiveTrainingSample& sample,
                                       VisualTrainingSource source, DatasetMatch match) {
  const auto& completion = *sample.source();
  const auto& selected = sample.selection();
  const auto crop = sample.region();
  if (crop.width > UINT16_MAX || crop.height > UINT16_MAX)
    throw contracts::InvalidIntentError("Training crop exceeds Annotation dimensions");
  const VisualExtent extent{crop.width, crop.height};
  source.sample_region = crop;
  source.destination = sample.directory(source.destination);
  if (source.crop)
    source.target = extent;
  const backend::data::SampleGeometry geometry(
      extent, extent, backend::imaging::resample::ImageResizeMode::Stretch);
  VisualTrainingDocument result;
  auto& meaning = result.meaning;
  meaning.source = std::move(source);
  meaning.provenance = completion.provenance();
  meaning.policy = selected.request->policy;
  meaning.inherited_confidence = selected.request->inherited_confidence;
  meaning.artifact = completion.catalog().artifact;
  if (match.any() && meaning.source.save_error.empty()) {
    try {
      const auto read = backend::data::read_compiled_image_geometry(meaning.source.bin);
      if (!read)
        throw std::runtime_error("Compiled save geometry is no longer available");
      VisualTrainingMatchedSource matched{.identity = read->identity};
      if (match.extent)
        matched.extent = meaning.source.target;
      if (match.resize)
        matched.resize = meaning.source.resize;
      if (!matched.matches(read->geometry.extent, read->geometry.resize))
        throw std::runtime_error("Compiled save geometry changed before review");
      meaning.matched_source = matched;
    } catch (const std::exception& error) {
      meaning.source.save_error = std::string_view(error.what()).substr(0, kTrainingSaveErrorBytes);
    }
  }
  const live::LiveTrainingSample::Projection projection(
      sample, [&](const live::LiveTrainingSample::Candidate& candidate) {
        if (meaning.candidates.size() == contracts::kAnnotationObjectCapacity)
          throw contracts::InvalidIntentError("Training candidate capacity exceeded");
        meaning.candidates.push_back(candidate.facts());
      });
  VisualDocument document;
  document.scene.document = meaning.source.document.resource;
  meaning.source.class_domain = completion.catalog().domain;
  if (meaning.source.class_domain == backend::data::catalog::ClassReferenceDomain::Foreground &&
      completion.catalog().catalog)
    document.SetCatalog(*sample.catalog());
  document.scene.palette = annotation_class_palette(document.scene.categories.size());
  document.scene.frame_width = static_cast<std::uint16_t>(crop.width);
  document.scene.frame_height = static_cast<std::uint16_t>(crop.height);
  document.scene.frame_ready = true;
  /// Names the raster operations used to transfer training masks into editable geometry.
  namespace raster = backend::imaging::raster;
  raster::TrainingSampleImage::Masks support;
  if (projection.mask_count()) {
    live::LiveSampleBudget::RequirePreparation(
        raster::TrainingSampleImage::MaskWorkspaceBytes(geometry),
        "Training crop exceeds preparation capacity");
    auto image = sample.image();
    raster::TrainingSampleImage workspace(frameworks::gpu::DeviceContext(
        image.device, frameworks::gpu::cuda_image_copy_backend(),
        frameworks::gpu::DeviceContextMode::PrimaryInterop, -1, completion.execution()));
    support = workspace.PrepareMasks(std::move(image), geometry, projection.instances(),
                                     sample.custody(), contracts::kAnnotationMaskRunCapacity);
  } else
    support.resize(projection.instances().size());
  std::size_t remaining = contracts::kAnnotationMaskRunCapacity;
  projection.VisitObjects(
      geometry, support, [&](const live::LiveTrainingSample::Object& projected) {
        contracts::AnnotationObject object;
        if (projected.runs) {
          object.mask.present = true;
          object.mask.runs =
              split_selection_rows(*projected.runs, extent.width, extent.height, remaining);
          remaining -= object.mask.runs.size();
        }
        object.box = live_box(projected.shape.box);
        object.category = static_cast<std::uint16_t>(projected.category);
        const auto layer = projected.origin.authored_layer;
        object.name = contracts::AnnotationText::From(
            layer ? "layer " + std::to_string(*layer)
                  : "object " + std::to_string(result.origins.size() + 1));
        document.AppendSourceObject(std::move(object), {}, projected.shape.joints);
        result.origins.push_back(projected.origin);
      });
  result.scene = std::move(document.scene);
  return result;
}
}  // namespace mmltk::controller
