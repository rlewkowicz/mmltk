#include "src/backend/media/live/live_sample_collector.h"
#include <cstdlib>
#include "src/backend/media/live/live_display_timing.h"
#include "src/backend/media/live/live_analysis_measurement.h"
#include "src/backend/media/live/live_performance_window.h"
#include "src/common/system/time_utils.h"
#include "src/common/types/generation.h"
#include "src/common/types/exception_message.h"
#include "src/controller/presentation/visual_training_document.h"
#include "src/controller/subsystems/system/compute_intent_materializer.h"
#include "src/controller/presentation/workspace_input.h"
#include "src/controller/subsystems/live/live_system.h"
#include "src/controller/subsystems/live/live_analysis_configuration.h"
#include "src/controller/services/settings/settings_system.h"
#include "src/controller/contracts/settings.h"
#include "src/controller/subsystems/system/model_system.h"
#include "src/controller/subsystems/system/dataset_system.h"
#include "src/backend/data/compiled/compiled_format_limits.h"
#include "src/backend/data/compiled/compiled_image_geometry.h"
#include "src/controller/subsystems/export/export_system.h"
#include "src/controller/contracts/model_selection.h"
#include "src/controller/presentation/annotation_palette.h"
#include "src/frameworks/serialization/reflected_cbor.h"
#include "src/backend/imaging/raster/image_assist.h"
#include "src/backend/imaging/raster/training_sample_image.h"
#include "src/backend/media/live/live_training_sample.h"
#include "src/frameworks/gpu/cuda/cuda_error.h"
#include "src/frameworks/gpu/memory/device_dma_pool.h"
#include "src/frameworks/gpu/cuda/cuda_context_scope.h"
#include <cmath>
#include <concepts>
#include <format>
#include <meta>
#include <spdlog/spdlog.h>
#include "src/controller/presentation/visual_runtime_owner.h"
#include "src/frameworks/gpu/image/image_failure.h"
#include "src/frameworks/gpu/image/image_source_binding.h"
#include "src/frameworks/gpu/runtime/system_image_runtime.h"
#include <condition_variable>
#include <thread>
#include <algorithm>
#include <atomic>
#include <array>
#include <iterator>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>
#include "src/controller/contracts/compute.h"
import mmltk.common.logging.mmltk_logging;
namespace mmltk::controller {
namespace live = backend::media::live;
namespace {
void trace_live_performance(const LiveCaptureFacts& facts, const live::LivePerformance& performance) noexcept {
 common::logging::observe("live", spdlog::level::trace, [&](auto& log) {
  auto summary = std::format(R"({{"event":"live.performance.summary","session":{})", facts.identity.session);
  frameworks::reflection::visit_materialized_members<live::LivePerformance>([&]<class Field>(const auto& field) {
   if constexpr (std::is_arithmetic_v<std::remove_cvref_t<decltype(performance.*Field::pointer)>> &&
                 std::meta::reflect_constant(Field::pointer) != std::meta::reflect_constant(&live::LivePerformance::window_size))
    std::format_to(std::back_inserter(summary), R"(,"{}":{})", field.member_name, performance.*Field::pointer);
  });
  summary.push_back('}');
  log.trace(std::string_view(summary));
 });
}
bool live_known_class(const live::LiveAnalysisRegion& region, std::size_t index) {
 const auto category = region.class_references[index];
 return region.class_domain == backend::data::catalog::ClassReferenceDomain::Foreground && region.class_catalog && category >= 0 && static_cast<std::size_t>(category) < region.class_catalog->size();
}
void validate_live_joints(const live::LiveAnalysisRegion& region, std::size_t index) {
 if (!region.keypoints_available || !live_known_class(region, index)) return;
 const auto count = region.keypoint_counts[index];
 if (count < 0 || static_cast<std::size_t>(count) != region.class_catalog->keypoints(region.class_references[index]).names.size())
  throw contracts::InvalidIntentError("Live joint meaning differs from its class schema");
}
VisualSkeleton project_live_skeleton(const live::LiveAnalysisRegion& region, std::size_t index) {
 VisualSkeleton skeleton;
 if (!region.keypoints_available || !live_known_class(region, index)) return skeleton;
 validate_live_joints(region, index);
 skeleton.schema = region.class_catalog->keypoints(region.class_references[index]);
 const auto count = region.keypoint_counts[index];
 skeleton.joints.reserve(static_cast<std::size_t>(count));
 for (int joint = 0; joint < count; ++joint) {
  const auto& point = region.keypoints[index * region.keypoint_capacity + joint];
  VisualKeypoint value{.point = {point.x + static_cast<float>(region.source_region.x), point.y + static_cast<float>(region.source_region.y)}, .confidence = point.confidence};
  value.Sanitize();
  if (std::isfinite(point.covariance_xx) && std::isfinite(point.covariance_xy) && std::isfinite(point.covariance_yy))
   value.covariance = std::array{point.covariance_xx, point.covariance_xy, point.covariance_yy};
  skeleton.joints.push_back(value);
 }
 return skeleton;
}
bool visible_candidate(const live::LiveDecision* decision, const live::LiveAnalysisRegion& region, std::size_t index, float confidence) {
 return decision ? decision->display : region.confidences[index] >= confidence;
}
std::optional<LiveImageMetadata> project_live_metadata(const VisualFrame& frame, const live::LiveAnalysisProduct& analysis, live::LiveDisplaySettings display, bool complete_decisions) {
 LiveImageMetadata metadata{.frame = frame, .analyzed = analysis.analyzed(), .capture_frame = analysis.frame()};
 const auto& decisions = analysis.decisions();
 if (decisions) {
  metadata.view = decisions->view;
  metadata.preview_applied = decisions->preview_applied;
  metadata.decision_revision = decisions->policy->revision;
  metadata.background.assign_range(decisions->Clip());
  metadata.assist_failure = decisions->assist_failure.substr(0, kVisualFailureByteCapacity);
  if (decisions->candidates.size() > contracts::kAnnotationObjectCapacity) return std::nullopt;
  metadata.complete_decisions = complete_decisions;
  const auto visible = std::ranges::count(decisions->candidates, true, &live::LiveDecision::display);
  metadata.decisions.reserve(complete_decisions ? decisions->candidates.size() : static_cast<std::size_t>(visible));
  if (display.labels) metadata.labels.reserve(static_cast<std::size_t>(visible) + decisions->authored.size());
 }
 const auto append_label = [&](VisualObjectLabel label) {
  if (metadata.labels.size() == contracts::kAnnotationObjectCapacity) throw contracts::InvalidIntentError("Live labels exceed publication capacity");
  metadata.labels.push_back(std::move(label));
 };
 std::shared_ptr<const backend::data::catalog::ClassCatalog> catalog;
 std::size_t ordinal{};
 for (const auto& region : analysis.regions()) {
  if (region.count > contracts::kAnnotationObjectCapacity - ordinal) return std::nullopt;
  metadata.region_candidate_counts.push_back(static_cast<std::uint32_t>(region.count));
  if (region.class_catalog) {
   if (catalog && catalog != region.class_catalog && !catalog->ordered_equal(*region.class_catalog)) throw contracts::InvalidIntentError("Live regions disagree on class meaning");
   if (!catalog) catalog = region.class_catalog;
  }
  for (std::size_t index = 0; index < region.count; ++index, ++ordinal) {
   const auto* decision = decisions ? &decisions->candidates.at(ordinal) : nullptr;
   if (decision) {
    // Even hidden candidate evidence must be valid. Compact graphics metadata
    // must not turn an invalid native decision into a successful publication.
    if (!std::isfinite(decision->raw) || !std::isfinite(decision->evidence) || !std::isfinite(decision->adjusted) || !std::isfinite(decision->threshold) ||
        (decision->display_box && !std::ranges::all_of(*decision->display_box, [](float value) { return std::isfinite(value); })))
     return std::nullopt;
    if (complete_decisions || decision->display) metadata.decisions.push_back(*decision);
   }
   validate_live_joints(region, index);
   if (!display.labels || !visible_candidate(decision, region, index, display.confidence)) continue;
   const auto category = region.class_references[index];
   const auto box = region.Instance(index).box;
   VisualObjectLabel label{
    .box = {{box[0], box[1]}, {box[2], box[3]}},
    .class_reference = category,
    .class_domain = region.class_domain,
    .confidence = region.confidences[index],
    .skeleton = project_live_skeleton(region, index)
   };
   if (live_known_class(region, index)) {
    label.name = region.class_catalog->names()[category];
    label.color = annotation_class_color(static_cast<std::size_t>(category), region.class_catalog->size());
   }
   if (decision) {
    if (decision->display_box) label.box = {{(*decision->display_box)[0], (*decision->display_box)[1]}, {(*decision->display_box)[2], (*decision->display_box)[3]}};
    if (decision->track_id) {
     const auto suffix = " #" + std::to_string(decision->track_id);
     if (label.name.size() + suffix.size() <= 256) label.name += suffix;
    }
   }
   append_label(std::move(label));
  }
 }
 if (decisions && ordinal != decisions->candidates.size()) throw contracts::InvalidIntentError("Live display decisions differ from their candidates");
 if (display.labels && decisions && analysis.completion()->catalog().catalog) {
  const auto& label_catalog = *analysis.completion()->catalog().catalog;
  for (const auto& authored : decisions->authored) {
   const auto& mask = authored.mask;
   if (!mask.mask || !mask.bounds.valid()) continue;
   const auto b = mask.bounds;
   append_label(
    {.box = {{float(b.x), float(b.y)}, {float(b.x + b.width), float(b.y + b.height)}},
     .class_reference = authored.class_reference,
     .authored = true,
     .color = annotation_class_color(authored.class_reference, label_catalog.size()),
     .name = label_catalog.names()[authored.class_reference]});
  }
 }
 return metadata;
}
void build_live_document(VisualDocument& document, const VisualFrame& frame, const live::LiveAnalysisProduct& product, float confidence) {
 std::shared_ptr<const backend::data::catalog::ClassCatalog> catalog;
 // Each original crop has one mask allocation. Object entries select the
 // instance in that allocation; refined and authored masks have their own planes.
 struct MaskPlane final {
  backend::ml::runtime::AnalysisRegion region;
  live::LiveRetainedMasks plane;
 };
 struct Mask final {
  std::size_t plane, instance;
 };
 struct MaskSources final {
  std::vector<MaskPlane> planes;
  std::vector<Mask> objects;
 };
 auto masks = std::make_shared<MaskSources>();
 const auto& decisions = product.decisions();
 std::size_t candidates{};
 for (const auto& region : product.regions()) {
  if (region.count > contracts::kAnnotationObjectCapacity - candidates) throw contracts::InvalidIntentError("Live image metadata exceeds the aggregate publication capacity");
  candidates += region.count;
 }
 const auto capacity = candidates + (decisions ? decisions->authored.size() : 0);
 masks->objects.reserve(capacity);
 masks->planes.reserve(product.regions().size());
 document.scene.objects.reserve(capacity);
 document.mask_bounds.reserve(capacity);
 const auto normalized_bounds = [&](backend::ml::runtime::AnalysisRegion area) -> std::array<float, 4> {
  return {
   float(area.x) / float(frame.extent.width), float(area.y) / float(frame.extent.height), float(area.x + area.width) / float(frame.extent.width),
   float(area.y + area.height) / float(frame.extent.height)
  };
 };
 const auto append_refined = [&](const auto& mask, backend::ml::runtime::AnalysisRegion area) {
  masks->objects.push_back({masks->planes.size(), 0});
  masks->planes.push_back({area, live::LiveRetainedMasks::Binary(mask, decisions, product.completion()->image().device)});
 };
 std::size_t ordinal{};
 for (const auto& region : product.regions()) {
  if (region.class_catalog) {
   if (catalog && catalog != region.class_catalog && !catalog->ordered_equal(*region.class_catalog)) throw contracts::InvalidIntentError("Live regions disagree on class meaning");
   if (!catalog) {
    catalog = region.class_catalog;
    document.SetCatalog(*catalog);
   }
  }
  std::optional<std::size_t> original_plane;
  const auto bounds = normalized_bounds(region.source_region);
  const bool foreground = region.class_domain == backend::data::catalog::ClassReferenceDomain::Foreground;
  for (std::size_t index = 0; index < region.count; ++index, ++ordinal) {
   const auto* decision = decisions ? &decisions->candidates.at(ordinal) : nullptr;
   if (!catalog || !foreground || !visible_candidate(decision, region, index, confidence)) continue;
   const auto* refinement = decisions ? decisions->Refinement(ordinal) : nullptr;
   if (refinement && !refinement->bounds.valid()) continue;
   const auto category = region.class_references[index];
   const auto box = region.Instance(index).box;
   const contracts::AnnotationBox annotation_box{{box[0], box[1]}, {box[2], box[3]}};
   contracts::AnnotationObject object{.name = contracts::AnnotationText::From("object " + std::to_string(document.scene.objects.size() + 1U)), .box = annotation_box};
   if (refinement) {
    const auto b = refinement->bounds;
    object.box = {{float(b.x), float(b.y)}, {float(b.x + b.width), float(b.y + b.height)}};
   }
   object.category = static_cast<std::uint16_t>(category);
   object.mask.present = refinement || region.masks_available;
   const auto joints = project_live_skeleton(region, index).Annotations();
   if (refinement) {
    const backend::ml::runtime::AnalysisRegion area{refinement->area.x, refinement->area.y, refinement->area.width, refinement->area.height};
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
   const auto& mask = authored.mask;
   if (!mask.mask || !mask.bounds.valid()) continue;
   const auto b = mask.bounds, a = mask.area;
   const contracts::AnnotationBox box{{float(b.x), float(b.y)}, {float(b.x + b.width), float(b.y + b.height)}};
   contracts::AnnotationObject object{.name = contracts::AnnotationText::From("layer " + std::to_string(authored.layer.value)), .box = box};
   object.category = static_cast<std::uint16_t>(authored.class_reference);
   object.mask.present = true;
   const backend::ml::runtime::AnalysisRegion area{a.x, a.y, a.width, a.height};
   document.AppendSourceObject(std::move(object), normalized_bounds(area), {});
   append_refined(mask, area);
  }
 }
 if (!catalog) document.scene.categories.push_back({.value = "object"});
 document.scene.palette = annotation_class_palette(document.scene.categories.size());
 document.read_mask = [masks, extent = frame.extent](std::size_t index, VisualDocument::MaskScratch& scratch) -> VisualDocument::MaskSampler {
  if (index >= masks->objects.size()) return {};
  const auto& mask = masks->objects[index];
  const auto& plane = masks->planes[mask.plane];
  auto pixels = plane.plane.Read(mask.instance, scratch);
  if (!pixels.data) return {};
  return [pixels, area = plane.region, extent](float x, float y) {
   const auto px = std::floor(x * float(extent.width)) - float(area.x), py = std::floor(y * float(extent.height)) - float(area.y);
   return px >= 0 && py >= 0 && px < float(area.width) && py < float(area.height) && pixels.contains(static_cast<unsigned>(px), static_cast<unsigned>(py), area.width, area.height);
  };
 };
}
// A following image reserves its exact document identity immediately. The
// scene and object-indexed mask table are needed only when a document is read.
class LiveDocumentState final {
public:
 explicit LiveDocumentState(const VisualFrame& frame) : document_(std::make_shared<VisualDocument>()) {
  document_->BindResource(contracts::WorkspaceResource::From("live://frame", frame.revision));
  facts_ = document_->facts();
 }
 [[nodiscard]] const VisualDocumentFacts& facts() const noexcept { return facts_; }
 [[nodiscard]] std::shared_ptr<const VisualDocument> Read(const VisualFrame& frame, const live::LiveAnalysisProduct& product, float confidence) {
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

private:
 std::shared_ptr<VisualDocument> document_;
 VisualDocumentFacts facts_;
 std::mutex mutex_;
 bool complete_{};
};
VisualTrainingDocument refine_document(const live::LiveTrainingSample& sample, VisualTrainingSource source, bool match_resize) {
 const auto& completion = *sample.source();
 const auto& selected = sample.selection();
 const auto& crop = completion.capture().sampled;
 if (crop.width > UINT16_MAX || crop.height > UINT16_MAX) throw contracts::InvalidIntentError("Training crop exceeds Annotation dimensions");
 const VisualExtent extent{crop.width, crop.height};
 const backend::data::SampleGeometry geometry(extent, extent, backend::imaging::resample::ImageResizeMode::Stretch);
 VisualTrainingDocument result;
 auto& meaning = result.meaning;
 meaning.source = std::move(source);
 meaning.policy = selected.request->policy;
 meaning.inherited_confidence = selected.request->inherited_confidence;
 if (const auto& artifact = completion.catalog().artifact) {
  if (artifact->file) meaning.artifact_digest = artifact->file->sha256;
  meaning.descriptor_digest = artifact->descriptor;
  meaning.companion_digest = artifact->companion;
 }
 const bool match_extent = meaning.source.size == live::LiveSaveSize::MatchDataset;
 if ((match_extent || match_resize) && meaning.source.save_error.empty()) {
  try {
   const auto read = backend::data::read_compiled_image_geometry(meaning.source.bin);
   if (!read) throw std::runtime_error("Compiled save geometry is no longer available");
   VisualTrainingMatchedSource matched{.identity = read->identity};
   if (match_extent) matched.extent = meaning.source.target;
   if (match_resize) matched.resize = meaning.source.resize;
   if (!matched.matches(read->geometry.extent, read->geometry.resize)) throw std::runtime_error("Compiled save geometry changed before review");
   meaning.matched_source = matched;
  } catch (const std::exception& error) { meaning.source.save_error = std::string_view(error.what()).substr(0, 512); }
 }
 std::vector<live::LiveTrainingSample::Candidate> positives;
 std::vector<backend::imaging::raster::AssistInstance> instances;
 sample.VisitCandidates([&](live::LiveTrainingSample::Candidate candidate) {
  if (meaning.candidates.size() == contracts::kAnnotationObjectCapacity) throw contracts::InvalidIntentError("Training candidate capacity exceeded");
  meaning.candidates.push_back(candidate.facts());
  if (candidate.needs_projection()) {
   positives.push_back(candidate);
   instances.push_back(candidate.Instance());
  }
 });
 VisualDocument document;
 document.scene.document = meaning.source.document.resource;
 meaning.source.class_domain = completion.catalog().domain;
 if (meaning.source.class_domain == backend::data::catalog::ClassReferenceDomain::Foreground && completion.catalog().catalog) document.SetCatalog(*completion.catalog().catalog);
 document.scene.palette = annotation_class_palette(document.scene.categories.size());
 document.scene.frame_width = static_cast<std::uint16_t>(crop.width);
 document.scene.frame_height = static_cast<std::uint16_t>(crop.height);
 document.scene.frame_ready = true;
 namespace raster = backend::imaging::raster;
 std::vector<const live::LiveAuthoredMask*> authored;
 for (const auto& object : selected.authored)
  if (object.mask.mask && object.mask.bounds.valid()) {
   authored.push_back(&object);
   instances.push_back(object.Instance());
  }
 auto support = raster::TrainingSampleImage::Masks(instances.size());
 if (std::ranges::any_of(instances, [](const auto& instance) { return instance.mask != nullptr; })) {
  if (raster::TrainingSampleImage::MaskWorkspaceBytes(geometry) > (320U << 20)) throw std::length_error("Training crop exceeds preparation capacity");
  auto image = completion.image();
  raster::TrainingSampleImage workspace(
   frameworks::gpu::DeviceContext(image.device, frameworks::gpu::cuda_image_copy_backend(), frameworks::gpu::DeviceContextMode::PrimaryInterop, -1, completion.execution()));
  support = workspace.PrepareMasks(std::move(image), geometry, instances, sample.custody(), contracts::kAnnotationMaskRunCapacity);
 }
 std::size_t remaining = contracts::kAnnotationMaskRunCapacity;
 const auto install_mask = [&](contracts::AnnotationObject& object, std::span<const backend::data::RLEPair> runs) {
  object.mask.present = true;
  object.mask.runs = split_selection_rows(runs, extent.width, extent.height, remaining);
  remaining -= object.mask.runs.size();
 };
 for (std::size_t i = 0; i < positives.size(); ++i) {
  const auto& candidate = positives[i];
  const std::optional<std::span<const backend::data::RLEPair>> runs = support[i];
  contracts::AnnotationObject object;
  const auto projected = candidate.Project(geometry, runs);
  if (!projected) continue;
  if (runs) install_mask(object, *runs);
  const auto& box = projected->shape.box;
  object.box = {{float(box[0]), float(box[1])}, {float(box[2]), float(box[3])}};
  object.category = static_cast<std::uint16_t>(candidate.decision.class_reference);
  object.name = contracts::AnnotationText::From("object " + std::to_string(result.origins.size() + 1));
  document.AppendSourceObject(std::move(object), {}, projected->shape.joints);
  result.origins.push_back(projected->origin);
 }
 for (std::size_t i = 0; i < authored.size(); ++i) {
  const auto& value = *authored[i];
  const auto& runs = support[positives.size() + i];
  const auto shape = live::LiveTrainingSample::ProjectAuthored(value, geometry, runs);
  if (!shape) continue;
  contracts::AnnotationObject object;
  install_mask(object, *runs);
  object.box = {{float(shape->box[0]), float(shape->box[1])}, {float(shape->box[2]), float(shape->box[3])}};
  object.category = static_cast<std::uint16_t>(value.class_reference);
  object.name = contracts::AnnotationText::From("layer " + std::to_string(value.layer.value));
  document.AppendSourceObject(std::move(object), {}, {});
  result.origins.push_back({completion.frame(), completion.generation(), {}, value.layer.value});
 }
 result.scene = std::move(document.scene);
 return result;
}
std::string describe_capture_status(const backend::media::capture::Status& status) {
 if (status.ok()) return {};
 return status.message + " (status " + std::to_string(std::to_underlying(status.code)) + ")";
}
std::string describe_capture_stop(const LiveStopResult& stopped) {
 auto detail = describe_capture_status(stopped.operation);
 const auto retirement = describe_capture_status(stopped.retirement);
 if (!retirement.empty() && detail != retirement) {
  if (!detail.empty()) detail += "; ";
  detail += retirement;
 }
 return detail;
}
}  // namespace
bool LiveAlgorithm::Capture(frameworks::gpu::SystemImageRuntime& runtime, frameworks::gpu::SystemImageRuntime::OutputCandidate& candidate, const LiveOutputGeometry& output,
 live::LiveAnalysisProduct& analysis, std::exception_ptr& render_refusal, std::stop_token stop) {
 live::LiveCompositeOutputLease read;
 render_refusal = {};
 bool captured = false;
 const auto previous = candidate.transparent_semantic();
 frameworks::gpu::ImagePlaneView transparent{};
 try {
  if (output.binding.typed()) candidate.BindSource(output.binding);
  if (auto observer = live::performance::AnalysisMeasurement::read_observer(output.arrival, output.model_generation, output.binding)) candidate.ObserveRelease(std::move(observer));
  runtime.PublishRetained(candidate, output.extent.width, output.extent.height, [&](auto target, auto semantic, auto stream) {
   const bool already_transparent =
    previous.valid() && previous.allocation == semantic.allocation && previous.descriptor.width >= semantic.descriptor.width && previous.descriptor.height >= semantic.descriptor.height;
   captured = EnqueueCapture(target, semantic, stream, read, analysis, stop, already_transparent);
   if (captured && read && read.view().semantic_transparent) transparent = semantic;
   if (captured && !output.capture.preview) {
    try {
     if (RenderAnalysis(semantic, stream, analysis, output.display)) transparent = {};
    } catch (const std::invalid_argument&) {
     render_refusal = std::current_exception();
     throw;
    }
   }
  });
 } catch (const frameworks::gpu::ImageStreamExecutionFailure&) { throw; } catch (const frameworks::gpu::CudaContextFailure&) {
  throw;
 } catch (...) {
  // PublishRetained rethrows the submission error after proving physical completion.
  std::move(read).Complete();
  if (std::current_exception() == render_refusal) return captured;
  throw;
 }
 std::move(read).Complete();
 if (transparent.valid()) candidate.RememberTransparentSemantic(transparent);
 return captured;
}
void LiveAlgorithm::Start(const LiveCaptureStart& request, std::shared_ptr<const LiveAnalysisConfiguration> analysis, std::stop_token stop) {
 if (capture_open_ || !stopped_.retirement.ok()) throw std::logic_error("Live capture has outstanding custody");
 stopped_ = {};
 stopped_by_retirement_ = false;
 capture_open_ = true;
 OpenCapture(request, std::move(analysis), stop);
}
const LiveStopResult& LiveAlgorithm::Stop() noexcept {
 if (std::exchange(capture_open_, false)) stopped_ = CloseCapture();
 return stopped_;
}
void LiveAlgorithm::StopIngress() noexcept {
 if (capture_open_) {
  stopped_by_retirement_ = true;
  static_cast<void>(Stop());
 }
}
LiveAlgorithm::Release LiveAlgorithm::ReleaseResources() noexcept {
 auto released = ReleaseReceiverResources();
 try {
  if (assist_workspace_) assist_workspace_->Wait();
 } catch (...) {
  released.all_released = false;
  released.failure = frameworks::gpu::combine_image_failures(released.failure, std::current_exception());
 }
 assist_workspace_.reset();
 assist_context_ = {};
 if (!stopped_.retirement.ok() || (stopped_by_retirement_ && !stopped_.operation.ok())) {
  released.all_released = released.all_released && stopped_.retirement.ok();
  try {
   throw std::runtime_error(describe_capture_stop(stopped_));
  } catch (...) { released.failure = frameworks::gpu::combine_image_failures(released.failure, std::current_exception()); }
 }
 return released;
}
LiveAssistClickResult LiveAlgorithm::PickAssist(const LiveAssistClick& click, const live::LiveAssistLayer& layer, const live::LiveSpatialBinding& binding,
 frameworks::gpu::BorrowedImageProductReadView image, std::span<const backend::imaging::raster::AssistInstance> detections, std::stop_token stop) {
 namespace raster = backend::imaging::raster;
 if (!image.valid()) throw contracts::BusyError("Live assist image expired");
 auto context = image.plane(0).context();
 if (!assist_workspace_ || assist_context_ != context) {
  assist_workspace_ = std::make_unique<raster::ImageAssistWorkspace>(context, 128U << 20);
  assist_context_ = context;
 }
 LiveAssistClickResult result{.request = click};
 const auto frame = assist_workspace_->Bind(raster::AssistImage::FromCompletedClean(std::move(image)));
 try {
  if (!click.seed)
   result.swatch = assist_workspace_->Pick(frame, click.x, click.y);
  else {
   auto domain = layer.domain;
   if (domain) {
    domain->x -= binding.sampled.x;
    domain->y -= binding.sampled.y;
   }
   raster::AssistLayer selected{layer.enabled ? &layer.recipe : nullptr, domain, 1, false, layer.outside_domain};
   if (layer.detection_domain) selected.detections = detections;
   raster::AssistSeedQuery query{0, click.x, click.y};
   if (click.shape == backend::imaging::AssistSeedShape::Brush) {
    const bool inside = !domain || (click.x >= domain->x && click.y >= domain->y && click.x - domain->x < domain->width && click.y - domain->y < domain->height);
    const bool detected = !layer.detection_domain || std::ranges::any_of(detections, [&](const auto& detection) {
     const auto& b = detection.box;
     const auto x = static_cast<float>(click.x) + .5F, y = static_cast<float>(click.y) + .5F;
     return x >= b[0] && y >= b[1] && x < b[2] && y < b[3];
    });
    result.eligible = layer.enabled && layer.recipe.connected && (layer.outside_domain != inside) && detected;
   } else
    result.eligible = assist_workspace_->Evaluate(frame, std::span{&selected, 1}, {}, {}, {}, {.seed = &query}, {}, stop) && query.eligible;
   if (!result.eligible) result.detail = "Seed is outside eligible connected support";
  }
 } catch (...) {
  assist_workspace_->ReleaseFrame(frame);
  throw;
 }
 assist_workspace_->ReleaseFrame(frame);
 return result;
}
struct LivePublishedSample final {
 frameworks::gpu::SystemImageRuntime::CompletedOutput pixels;
 LiveImageMetadata metadata;
 std::shared_ptr<const live::LiveAnalysisProduct> analysis;
 std::shared_ptr<LiveDocumentState> document;
 std::shared_ptr<const live::LiveFrameDecisions> selection;
 std::optional<LiveReadyModel> model;
 live::LiveDisplaySettings display;
 backend::media::capture::SourceArrival arrival{};
 std::uint64_t produced_ns{};
};
LiveAnalysisRead::LiveAnalysisRead(std::shared_ptr<const LivePublishedSample> sample, frameworks::gpu::BorrowedImageProductReadView image) noexcept
    : sample_(std::move(sample)), image_(std::move(image)) {}
bool LiveAnalysisRead::valid() const noexcept { return image_.valid() && sample_ && sample_->analysis && sample_->analysis->ready(); }
const VisualFrame& LiveAnalysisRead::frame() const noexcept {
 static const VisualFrame empty{};
 return sample_ ? sample_->metadata.frame : empty;
}
const std::optional<LiveReadyModel>& LiveAnalysisRead::model() const noexcept {
 static const std::optional<LiveReadyModel> empty;
 return sample_ ? sample_->model : empty;
}
const std::shared_ptr<const live::LiveFrameDecisions>& LiveAnalysisRead::selection() const noexcept {
 static const std::shared_ptr<const live::LiveFrameDecisions> empty;
 return sample_ ? sample_->selection : empty;
}
const live::LiveAnalysisProduct& LiveAnalysisRead::analysis() const { return *sample_->analysis; }
VisualDocumentRead LiveAnalysisRead::TakeDocument() && {
 if (!valid()) return {};
 auto encoded = frameworks::serialization::reflected_transport_value(sample_->metadata);
 if (!encoded || !sample_->document) throw contracts::InvalidIntentError("Live image meaning cannot be encoded");
 auto document = sample_->document->Read(sample_->metadata.frame, *sample_->analysis, sample_->display.confidence);
 return {std::move(image_), std::move(document), std::make_shared<const frameworks::serialization::wire::Value>(std::move(*encoded))};
}
class LiveSystem::Impl final {
 WorkspaceInput input_;

public:
 Impl(const VisualDeviceSettings settings, LiveRuntimeFactory factory, SystemEventSink<event_type> events, VisualDiagnosticSink diagnostics, SettingsSystem* application_settings, ModelSystem* model,
  LiveNativeConfiguration configuration, DatasetSystem* dataset)
     : settings_(settings),
       application_settings_(application_settings),
       model_(model),
       dataset_(dataset),
       events_(std::move(events)),
       diagnostics_(diagnostics),
       configuration_(std::move(configuration)),
       admitted_device_(settings.device),
       worker_(settings.device,
        [this, factory = std::move(factory)](int ordinal, auto revisions) {
         auto device = settings_;
         device.device = ordinal;
         if (ordinal != settings_.device) device.numa_node = -1;
         return factory(device, configuration_, std::move(revisions));
        }, [this](const std::exception_ptr failure) { Settle(failure, !worker_.HasRuntime()); }),
       discovery_([this](std::stop_token stop) { Discover(stop); }),
       geometry_worker_([this](std::stop_token stop) { ResolveGeometryChanges(stop); }) {
  if (!settings_.valid()) throw contracts::InvalidIntentError("Live device settings are invalid");
  configuration_.samples = std::make_shared<live::LiveSampleCollector>([this](live::LiveCollectionState current) {
   {
    std::lock_guard lock(mutex_);
    if (shutting_down_ || current.revision < state_.collection.revision) return;
    // Materialize the entire replacement before touching the cached revision.
    static_assert(std::is_nothrow_move_assignable_v<live::LiveCollectionState>);
    if (current.revision != state_.collection.revision) state_.collection = live::LiveCollectionState(current);
   }
   // An intent or reconnect can already hold this revision. Only delivery
   // acknowledges the compact event to the collector.
   if (events_) events_(LiveCollectionChanged{std::move(current)});
  });
  if (application_settings_) {
   std::lock_guard lock(mutex_);
   ScheduleGeometry();
  }
  worker_.RegisterContinuation([this](auto& runtime, const std::stop_token stop) { return Capture(runtime, stop); }, {}, true);
 }
 ~Impl() { Shutdown(); }
 LiveVideoDevicesChanged RefreshVideoDevices() {
  std::scoped_lock lock(mutex_);
  if (shutting_down_) throw contracts::UnavailableError("Live device discovery is stopped");
  if (!devices_.refreshing && !state_.running) {
   ++devices_.revision;
   devices_.refreshing = true;
   discovery_ready_.notify_one();
  }
  return devices_;
 }
 void Discover(std::stop_token stop) {
  std::unique_lock lock(mutex_);
  while (discovery_ready_.wait(lock, stop, [this] { return devices_.refreshing; }) && !stop.stop_requested()) {
   lock.unlock();
   backend::media::capture::VideoDeviceInventory inventory;
   try {
    const auto selected = application_settings_ ? application_settings_->snapshot().settings_state.workflows.live.video_device_path : std::string{};
    inventory = backend::media::capture::discover_video_devices(configuration_.video_device_directory, configuration_.capture_api, stop, selected);
   } catch (const std::exception& error) { inventory.error = std::string_view{error.what()}.substr(0, frameworks::reflection::kMaximumNameBytes); }
   lock.lock();
   if (stop.stop_requested()) return;
   devices_.inventory = std::move(inventory);
   devices_.refreshing = false;
   ++devices_.revision;
   auto result = devices_;
   lock.unlock();
   Publish(std::move(result));
   lock.lock();
  }
 }
 LiveSnapshot Start(LiveStart request) {
  if (!request.rate_cap.denominator) throw contracts::InvalidIntentError("Live frame-rate denominator must be positive");
  if (request.source == LiveSource::VideoDevice) {
   if (request.extent == VisualExtent{}) request.extent = {configuration_.capture_width, configuration_.capture_height};
   if (!request.extent.valid()) throw contracts::InvalidIntentError("Live camera width and height must both be positive");
   if (request.extent.width > settings_.maximum_width || request.extent.height > settings_.maximum_height)
    throw contracts::InvalidIntentError("Live camera size " + std::to_string(request.extent.width) + "x" + std::to_string(request.extent.height) + " exceeds capture capacity " +
                                        std::to_string(settings_.maximum_width) + "x" + std::to_string(settings_.maximum_height));
  }
  request.rate_cap = request.rate_cap.normalized_cap();
  auto device = settings_.device;
  contracts::LiveViewState live_settings;
  if (application_settings_) {
   application_settings_->require_loaded();
   auto installed = application_settings_->snapshot();
   live_settings = std::move(installed.settings_state.workflows.live);
   device = live_settings.request.device_id;
   if (std::ranges::none_of(installed.cuda_devices, [device](const auto& gpu) { return gpu.ordinal == device; }))
    throw contracts::UnavailableError("Live CUDA GPU " + std::to_string(device) + " is unavailable");
  }
  LiveCaptureStart capture{
   request, std::move(live_settings.video_device_path), live_settings.capture_crop,
   application_settings_ ? std::move(live_settings.capture_regions) : std::vector<backend::media::live::LiveCropPlacement>{}, live_settings.capture_transport
  };
  const auto initial_capture = LiveCaptureFacts::initial(request.source);
  std::scoped_lock state_lock(mutex_);
  if (shutting_down_) throw contracts::UnavailableError("Live is shutting down");
  if (state_.running) throw contracts::BusyError("Live is already running");
  const auto admitted_revision = contracts::next_compute_generation(state_.revision);
  if (!admitted_revision) throw contracts::FailedError("Live observation revision exhausted");
  std::stop_source next_stop;
  if (!worker_.SubmitDiscrete(
       [this, request = std::move(capture), stop = next_stop.get_token()](
        mmltk::frameworks::gpu::SystemImageRuntime& runtime, const std::stop_token) mutable -> detail::VisualRuntimeOwner::Notification {
   auto* const algorithm = dynamic_cast<LiveAlgorithm*>(runtime.model());
   if (algorithm == nullptr) throw std::runtime_error("Live capture data plane is unavailable");
   algorithm->SetOutputAvailableSink([this] { static_cast<void>(worker_.NotifyContinuation()); });
   try {
    qualification_ = application_settings_ ? application_settings_->BeginCapture() : nullptr;
    if (stop.stop_requested()) return [this] { Settle(); };
    if (qualification_ && (configuration_.fixture_origin || configuration_.retained_reader_document || !configuration_.screen_bus_address.empty() || configuration_.capture_api.ioctl ||
                           configuration_.capture_api.context || configuration_.capture_api.host_storage_released || std::getenv("MMLTK_QUALIFY_CAPTURE")))
     throw std::runtime_error("Fixture capture cannot verify an application route");
    request.qualification = qualification_;
    algorithm->Start(request, {}, stop);
   } catch (...) {
    const auto failure = std::current_exception();
    const auto& stopped = algorithm->Stop();
    if (!stopped.retirement.ok()) throw std::runtime_error(visual_failure_detail(failure, "Live startup failed") + "; " + describe_capture_status(stopped.retirement));
    return [this, failure] { Settle(failure); };
   }
   if (stop.stop_requested()) return FinishCapture(runtime, *algorithm, FinishReason::Stop);
   bool migrated_frame = false;
   std::shared_ptr<const LivePublishedSample> previous_sample;
   {
    std::scoped_lock lock(mutex_);
    previous_sample = committed_;
   }
   const auto previous = preview_ ? preview_->pixels : previous_sample ? previous_sample->pixels : frameworks::gpu::SystemImageRuntime::CompletedOutput{};
   if (previous.valid() && !runtime.Completed().valid()) {
    // Migrate the selected stopped surface before admitting another frame.
    static_cast<void>(runtime.CopyFrom(previous.Borrow()));
    auto migrated = runtime.Completed();
    std::shared_ptr<LivePublishedSample> sample;
    if (!preview_) {
     sample = std::make_shared<LivePublishedSample>(*previous_sample);
     sample->pixels = migrated;
     sample->metadata.frame.revision = migrated.revision();
     if (sample->document) {
      auto document = std::make_shared<LiveDocumentState>(sample->metadata.frame);
      sample->metadata.document = document->facts();
      sample->document = std::move(document);
     }
    }
    if (!ClaimStartup()) return FinishCapture(runtime, *algorithm, FinishReason::Stop);
    std::scoped_lock lock(mutex_);
    if (sample) {
     // An exact Hold may have reselected this surface while its pixels migrated.
     sample->selection = committed_->selection;
     committed_ = std::move(sample);
     if (held_) Pin(committed_, false);
     state_.frame = committed_->metadata.frame;
     state_.document = committed_->metadata.document;
    } else {
     preview_->pixels = std::move(migrated);
     preview_->metadata.frame.revision = preview_->pixels.revision();
     state_.frame = preview_->metadata.frame;
     state_.document = preview_->metadata.document;
    }
    AdvanceRevision();
    migrated_frame = true;
   } else if (!ClaimStartup()) {
    return FinishCapture(runtime, *algorithm, FinishReason::Stop);
   }
   rate_cap_ = request.rate_cap;
   static_cast<void>(worker_.NotifyContinuation());
   if (migrated_frame) return [this] { Publish(LiveChanged{snapshot()}); };
   return {};
  },
       [this] { Settle(); }, false, device)) {
   throw contracts::BusyError("Live is already running");
  }
  ReleaseHold();
  following_refresh_ = false;
  admitted_device_ = device;
  state_.running = true;
  capture_started_ = false;
  settings_changed_ = true;
  state_.capture = initial_capture;
  if (application_settings_) {
   const auto selected = contracts::live_save_selection(application_settings_->snapshot().settings_state, {});
   state_.save_geometry = {.source = selected.source, .explicit_bin = selected.explicit_bin, .size = selected.format.size};
   reset_geometry_ = true;
   ScheduleGeometry();
  }
  producer_ = {};
  producer_watermark_ = {};
  receiver_timing_ = {};
  state_.performance = {};
  ClearModel();
  state_.crop_pending = false;
  edit_.reset();
  run_stop_ = std::move(next_stop);
  state_.cancellation_requested = false;
  state_.lifecycle_revision = state_.revision = *admitted_revision;
  return state_;
 }
 bool ClaimStartup() noexcept {
  std::scoped_lock lock(mutex_);
  if (state_.cancellation_requested || !worker_.TryCompleteActiveWork()) return false;
  capture_started_ = true;
  return true;
 }
 LiveSnapshot Edit(LiveCropCommand command) {
  std::scoped_lock lock(mutex_);
  if (!state_.running || state_.cancellation_requested) throw contracts::UnavailableError("Live capture is unavailable");
  const bool cancel = std::holds_alternative<backend::media::live::CancelLiveCrop>(command);
  // A cancellation can still withdraw a pending correction. The immutable
  // rejected layout remains in the editor if that correction never commits.
  if (state_.crop_pending) {
   if (!cancel) throw contracts::BusyError("Live crop change is pending");
  } else if (auto status = state_.capture.check(command); !status.ok()) {
   if (status.code == backend::media::capture::StatusCode::kInvalidArgument) throw contracts::InvalidIntentError(status.message);
   throw contracts::UnavailableError(status.message);
  }
  QueueEdit(std::move(command));
  return state_;
 }
 void QueueEdit(LiveCropCommand command) {
  std::stop_source next;
  static_cast<void>(edit_stop_.request_stop());
  edit_stop_ = std::move(next);
  edit_ = std::move(command);
  state_.crop_pending = true;
  RequestView();
  AdvanceRevision();
  static_cast<void>(worker_.NotifyContinuation());
 }
 LiveSnapshot Stop() noexcept {
  bool request_stop = false;
  std::stop_source stop{std::nostopstate};
  LiveSnapshot result;
  {
   std::scoped_lock lock(mutex_);
   if (state_.running && !state_.cancellation_requested) {
    ReleaseHold();
    start_collection_ = false;
    configuration_.samples->Stop();
    state_.collection = configuration_.samples->state();
    state_.cancellation_requested = true;
    ClearModel();
    if (const auto next = contracts::next_compute_generation(state_.revision)) state_.lifecycle_revision = state_.revision = *next;
    request_stop = true;
    stop = run_stop_;
   }
   result = state_;
  }
  if (request_stop) {
   static_cast<void>(stop.request_stop());
   if (!worker_.RequestActiveStop()) static_cast<void>(worker_.NotifyContinuation());
  }
  return result;
 }
 LiveSnapshot Collection(bool start) {
  std::lock_guard lock(mutex_);
  if (shutting_down_) throw contracts::UnavailableError("Live is shutting down");
  if (start) {
   if (!application_settings_ || !state_.running || state_.cancellation_requested || !state_.admitted_model || state_.capture.mode != LiveCaptureMode::Processing)
    throw contracts::UnavailableError("Collection requires a processing capture and an admitted model");
   configuration_.samples->PrepareStart();
   start_collection_ = true;
   reset_geometry_ = true;
   ScheduleGeometry();
  } else {
   start_collection_ = false;
   configuration_.samples->Stop();
  }
  state_.collection = configuration_.samples->state();
  AdvanceRevision();
  return state_;
 }
 void WaitForCaptureStop() noexcept {
  std::unique_lock lock(mutex_);
  settled_.wait(lock, [this] { return !state_.running; });
 }
 void Shutdown() noexcept {
  {
   std::scoped_lock lock(mutex_);
   shutting_down_ = true;
  }
  if (geometry_worker_.joinable()) {
   geometry_worker_.request_stop();
   geometry_worker_.join();
  }
  if (discovery_.joinable()) discovery_.request_stop();
  static_cast<void>(Stop());
  if (discovery_.joinable()) discovery_.join();
  WaitForCaptureStop();
  configuration_.samples->Shutdown();
  worker_.StopAndWait();
  {
   std::lock_guard lock(mutex_);
   ReleaseHold();
   committed_.reset();
   preview_.reset();
  }
  worker_.FinishStoppedRetirement();
 }
 bool settings_changed_{};
 std::shared_ptr<const LiveAnalysisConfiguration> installed_;
 bool stopped() const noexcept { return worker_.stopped(); }
 LiveSnapshot snapshot() {
  std::scoped_lock lock(mutex_);
  state_.collection = configuration_.samples->state();
  return state_;
 }
 void PublishTelemetry(const LiveTelemetry& value) noexcept { Publish(event_type{value}); }
 void Publish(event_type event) noexcept {
  if (!events_ || visual_events_failed_.load(std::memory_order_relaxed)) return;
  try {
   events_(std::move(event));
  } catch (...) { visual_events_failed_.store(true, std::memory_order_relaxed); }
 }
 void Settle(std::exception_ptr failure = {}, bool retired = false, bool clean_stop = false) noexcept {
  if (retired) {
   {
    std::lock_guard lock(mutex_);
    ReleaseHold();
    committed_.reset();
    preview_.reset();
   }
   failure = frameworks::gpu::combine_image_failures(failure, worker_.FinishDeferredRetirement());
  }
  std::shared_ptr<frameworks::gpu::CaptureQualification> verification;
  LiveSnapshot settled;
  int device;
  {
   std::scoped_lock lock(mutex_);
   if (!state_.running && !(retired && state_.frame.valid())) return;
   device = admitted_device_;
   verification = std::move(qualification_);
   ReleaseHold();
   start_collection_ = false;
   configuration_.samples->Stop();
   state_.collection = configuration_.samples->state();
   state_.running = false;
   capture_started_ = false;
   state_.capture.route_verified = false;
   if (failure) {
    state_.capture.mode = LiveCaptureMode::Failed;
    state_.capture.transport_refusal = visual_failure_detail(failure, "Live transport failed").substr(0, 512);
   }
   if (retired) {
    state_.frame = {};
    state_.document = {};
   }
   installed_.reset();
   ClearModel();
   state_.crop_pending = false;
   edit_.reset();
   state_.cancellation_requested = false;
   if (const auto next = contracts::next_compute_generation(state_.revision)) state_.lifecycle_revision = state_.revision = *next;
   settled = state_;
  }
  if (verification) verification->finish(clean_stop && !failure);
  settled_.notify_all();
  if (failure) {
   auto detail = visual_failure_detail(failure, "Live operation failed");
   common::logging::report_fatal("Live capture", detail);
   report_visual_worker_failure(diagnostics_, contracts::DiagnosticOwner::Live, device, detail);
   Publish(event_type{LiveFailed{std::move(settled), std::move(detail)}});
  } else
   Publish(event_type{LiveChanged{std::move(settled)}});
 }
 void SettingsChanged() noexcept {
  std::scoped_lock lock(mutex_);
  if (shutting_down_) return;
  ScheduleGeometry();
  if (!state_.running) return;
  settings_changed_ = true;
  if (held_ && application_settings_) {
   const auto current = application_settings_->snapshot();
   if (current.settings_state.workflows.live.display != desired_display_ || (held_->selection && current.live_policy_version != sampled_settings_version_)) {
    desired_display_ = current.settings_state.workflows.live.display;
    sampled_settings_version_ = current.live_policy_version;
    AdvanceRevision();
    RequestView();
   }
  }
  static_cast<void>(worker_.NotifyContinuation());
 }
 void InstallPolicyReceipt(std::optional<LivePolicyCandidate> preview) {
  AdvanceRevision();
  if (state_.view.preview.view != live::LiveAssistView::Off && state_.view.preview.view != live::LiveAssistView::Combined) {
   const auto installed = preview ? LivePolicyCandidate{} : application_settings_->live_policy_candidate();
   const auto& layers = preview ? preview->policy.layers : installed.policy.layers;
   if (std::ranges::find(layers, state_.view.preview.layer, &live::LiveAssistLayer::id) == layers.end()) state_.view.preview = {};
  }
  if (!preview) last_preview_edit_.reset();
  preview_policy_ = std::move(preview);
  state_.policy_revision = state_.revision;
  RequestView();
  settings_changed_ = true;
  static_cast<void>(worker_.NotifyContinuation());
 }
 void ScheduleGeometry() noexcept {
  if (!application_settings_) return;
  ++geometry_request_;
  geometry_ready_.notify_one();
 }
 void ResolveGeometryChanges(std::stop_token stop) {
  std::unique_lock lock(mutex_);
  std::uint64_t observed{};
  std::optional<contracts::LiveSaveSelection> previous;
  while (geometry_ready_.wait(lock, stop, [&] { return geometry_request_ != observed; }) && !stop.stop_requested()) {
   observed = geometry_request_;
   if (std::exchange(reset_geometry_, false)) previous.reset();
   const auto crop = state_.capture.committed;
   lock.unlock();
   const auto selected = contracts::live_save_selection(application_settings_->snapshot().settings_state, {crop.width, crop.height});
   if (previous && selected == *previous) {
    lock.lock();
    continue;
   }
   lock.lock();
   if (stop.stop_requested() || observed != geometry_request_) continue;
   previous.reset();
   configuration_.samples->ResolveDestination();
   state_.save_geometry = {.source = selected.source, .explicit_bin = selected.explicit_bin, .size = selected.format.size};
   AdvanceRevision();
   auto pending = state_;
   lock.unlock();
   Publish(LiveChanged{std::move(pending)});
   auto geometry = ResolveSaveGeometry(selected);
   lock.lock();
   if (stop.stop_requested() || observed != geometry_request_) continue;
   const auto active_crop = state_.capture.committed;
   if (contracts::live_save_selection(application_settings_->snapshot().settings_state, {active_crop.width, active_crop.height}) != selected) {
    ScheduleGeometry();
    continue;
   }
   previous = selected;
   const auto start = std::exchange(start_collection_, false);
   if (geometry.phase == LiveSaveGeometryPhase::Ready) {
    live::LiveSampleDestination destination{selected.destination, geometry.source.compiled_source, selected.format.size, geometry.extent, geometry.resize};
    configuration_.samples->Configure(destination, {}, [this, selected, destination] {
     const auto actual = ResolveSaveGeometry(selected);
     if (actual.phase != LiveSaveGeometryPhase::Ready || actual.extent != destination.extent || actual.resize != destination.resize)
      throw std::runtime_error(actual.detail.empty() ? "Selected dataset geometry changed before segment admission" : actual.detail);
    });
    if (start) {
     try {
      configuration_.samples->Start(catalog_);
     } catch (const std::exception& e) { configuration_.samples->Reject(e.what()); }
    }
   } else {
    configuration_.samples->Configure({}, geometry.detail);
    if (start) configuration_.samples->Reject(geometry.detail);
   }
   state_.collection = configuration_.samples->state();
   review_destination_ = selected.destination;
   review_match_resize_ = selected.format.resize == live::LiveResizePreference::MatchDataset;
   state_.save_geometry = std::move(geometry);
   AdvanceRevision();
   auto update = state_;
   lock.unlock();
   Publish(LiveChanged{std::move(update)});
   lock.lock();
  }
 }
 LivePolicyRead EffectivePolicy() const;
 // Called under the Live lock with one coherent installed Settings sample.
 LivePolicyRead PolicyFromInstalled(LivePolicyCandidate installed) const {
  const bool preview = preview_policy_ && preview_policy_->version == installed.version;
  return {installed.version, state_.policy_revision, installed.inherited_confidence, preview ? preview_policy_->policy : std::move(installed.policy)};
 }
 LiveSaveGeometry ResolveSaveGeometry(const contracts::LiveSaveSelection&) const;
 void ApplySettings(LiveAlgorithm& algorithm, int device) {
  if (!application_settings_) return;
  {
   std::scoped_lock lock(mutex_);
   if (!std::exchange(settings_changed_, false)) return;
  }
  auto installed_settings = application_settings_->snapshot();
  auto& settings = installed_settings.settings_state;
  settings.workflows.live.request.device_id = device;
  const auto& live = settings.workflows.live;
  if (const auto cap = live.rate_cap.normalized_cap(); rate_cap_ != cap) {
   algorithm.SetRateCap(cap);
   rate_cap_ = cap;
  }
  const auto selected = contracts::model_settings_projection(settings, contracts::FeatureId::Live).value_or(contracts::ModelSettingsProjection{});
  const auto phase = algorithm.ModelState().phase;
  const LiveModelSelection selection{selected, live.engine, live.request.deployment};
  const bool same = installed_ && (live.enable_model || phase == LiveModelPhase::Ready || phase == LiveModelPhase::Disabled) && selection == installed_->model;
  if (!same && (installed_ || live.enable_model)) {
   std::shared_ptr<LiveAnalysisConfiguration> next;
   if (live.enable_model) {
    next = std::make_shared<LiveAnalysisConfiguration>();
    next->model = selection;
    next->prepare = [this, device, weak = std::weak_ptr<const LiveAnalysisConfiguration>{next}](backend::ml::runtime::BorrowedCommandStream stream, std::stop_token stop) {
     const auto current = weak.lock();
     if (!current) throw std::runtime_error("Live model configuration expired");
     const auto& request = current->model;
     if (!model_) throw std::runtime_error("Live model acquisition is unavailable");
     const auto current_preparation = [&] { return !stop.stop_requested() && state_.running && !state_.cancellation_requested && current == installed_; };
     const auto progress = [&](const contracts::ModelProgress& value) {
      if (!value.valid()) throw std::runtime_error("Invalid model preparation progress");
      {
       std::scoped_lock lock(mutex_);
       if (!current_preparation()) return;
       preparation_progress_ = value;
      }
      static_cast<void>(worker_.NotifyContinuation());
     };
     auto acquired = model_->Acquire(request.selection, device, stop, progress);
     AdmittedModelArtifact input{
      .request = subsystems::system::ComputeIntentMaterializer::ModelArtifact(request.selection.key, acquired.artifact),
      .installed = std::move(acquired.evidence),
      .deployment = std::move(acquired.deployment)
     };
     auto prepared = ExportSystem::Prepare(std::move(input), request.engine, device, stream, stop, [&](const contracts::ComputeProgress& value) {
      progress({.stage = contracts::ModelProgressStage::PreparingEngine, .activity = value.status, .completed = value.completed, .total = value.total, .total_known = value.total != 0});
     }, request.deployment);
     {
      std::lock_guard lock(mutex_);
      if (current_preparation()) {
       prepared_task_ = acquired.task;
       prepared_precision_ = std::move(prepared.deployment);
      }
     }
     return prepared;
    };
   }
   {
    std::lock_guard lock(mutex_);
    installed_ = next;
    prepared_task_.reset();
    preparation_progress_ = {};
   }
   algorithm.ReplaceModel(std::move(next));
  }
  const auto display = live.display;
  std::shared_ptr<const LivePolicyRead> effective;
  live::LiveViewRequest view;
  {
   std::lock_guard lock(mutex_);
   const auto version = installed_settings.live_policy_version;
   const auto edit = state_.policy_revision;
   if (held_ && applied_policy_ && (applied_policy_->edit_revision != edit || applied_policy_->settings_version != version || desired_display_ != display) && held_attempt_ == state_.view.revision)
    RequestView();
   desired_display_ = display;
   sampled_settings_version_ = version;
   applied_display_ = display;
   applied_enabled_ = live.enable_model;
   if (!applied_policy_ || applied_policy_->settings_version != version || applied_policy_->edit_revision != edit || applied_policy_->inherited_confidence != display.confidence) {
    applied_policy_ = std::make_shared<const LivePolicyRead>(PolicyFromInstalled({version, display.confidence, std::move(settings.workflows.live.policy)}));
   }
   effective = applied_policy_;
   view = held_ ? live::LiveViewRequest{} : state_.view;
  }
  algorithm.ConfigurePolicy(std::move(effective), std::move(view));
  algorithm.ConfigureModel(live.enable_model, display);
 }
 static void AdvanceRevision(LiveTelemetry& observation, bool lifecycle) {
  const auto next = contracts::next_compute_generation(observation.revision);
  if (!next) throw std::overflow_error("Live observation revision exhausted");
  observation.revision = *next;
  if (lifecycle) observation.lifecycle_revision = *next;
 }
 void AdvanceRevision(bool lifecycle = true) { AdvanceRevision(state_, lifecycle); }

private:
 friend class LiveSystem;
 void ClearModel() {
  state_.model_phase = LiveModelPhase::Disabled;
  state_.admitted_model.reset();
  state_.catalog = {};
  catalog_ = {};
  state_.model_progress = {};
  prepared_task_.reset();
  preparation_progress_ = {};
  model_error_.clear();
 }
 [[nodiscard]] static LiveCatalogFact CatalogFact(const backend::ml::runtime::AnalysisCatalog& catalog, std::uint64_t& revision) {
  const auto rows = catalog.domain == backend::data::catalog::ClassReferenceDomain::Foreground && catalog.catalog ? catalog.catalog->size() : catalog.output_slots;
  LiveCatalogFact fact{++revision, catalog.domain, static_cast<std::uint32_t>(rows)};
  try {
   live::LiveSampleCollector::RequireCatalog(catalog);
  } catch (const std::invalid_argument& error) { fact.save_error = std::string_view(error.what()).substr(0, kVisualFailureByteCapacity); }
  return fact;
 }
 std::optional<LiveSnapshot> ObserveModel(const LiveModelState& model, std::uint64_t& catalog_revision) const {
  const bool ready = model.phase == LiveModelPhase::Ready && installed_ && prepared_task_;
  const auto& admitted = state_.admitted_model;
  const bool admission_changed = ready ? !admitted || admitted->generation != model.generation || admitted->task != *prepared_task_ || admitted->has_masks != model.has_masks ||
                                          admitted->has_keypoints != model.has_keypoints || admitted->dispatch != model.dispatch
                                       : admitted.has_value();
  if (!admission_changed && (!ready || catalog_ == model.catalog) && state_.model_phase == model.phase && model_error_ == model.error &&
      (model.phase != LiveModelPhase::Preparing || state_.model_progress == preparation_progress_))
   return {};
  auto observed = state_;
  if (ready) {
   if (!admitted || admitted->generation != model.generation || catalog_ != model.catalog) observed.catalog = CatalogFact(model.catalog, catalog_revision);
   observed.admitted_model = LiveReadyModel{installed_->model, *prepared_task_, model.generation, model.has_masks, model.has_keypoints, prepared_precision_, model.dispatch};
  } else {
   observed.admitted_model.reset();
   observed.catalog = {};
  }
  observed.model_phase = model.phase;
  observed.model_progress = model.phase == LiveModelPhase::Preparing ? preparation_progress_ : contracts::ModelProgress{};
  return observed;
 }
 [[nodiscard]] static const live::LiveDetectionCompletion* ProducerCompletion(const LivePublishedSample& sample, const LiveCaptureFacts& facts) noexcept {
  const auto& completion = sample.analysis->completion();
  if (!completion || !sample.analysis->analyzed() || !completion->initial() || !completion->refusal().empty() || !sample.model || sample.model->generation != completion->generation()) return nullptr;
  const auto id = completion->capture_frame();
  if (!id.valid() || id.session != facts.identity.session || !completion->frame().valid() || completion->frame() != sample.analysis->frame()) return nullptr;
  LiveFrameGeometry admitted{facts.source, facts.identity, facts.source_extent, facts.committed, false};
  admitted.crop_regions.assign_range(facts.regions);
  if (facts.mode != LiveCaptureMode::Processing || !facts.committed.fits_within(facts.source_extent) || sample.metadata.frame.extent != VisualExtent{facts.committed.width, facts.committed.height} ||
      completion->capture() != admitted || sample.metadata.capture != admitted)
   return nullptr;
  return completion.get();
 }
 bool GenerationChanged(const LiveSnapshot& next) const noexcept {
  return (next.admitted_model ? next.admitted_model->generation : 0) != (state_.admitted_model ? state_.admitted_model->generation : 0);
 }
 void InstallModelMeaning(const LiveModelState& model, std::string error) noexcept {
  catalog_ = state_.admitted_model ? model.catalog : backend::ml::runtime::AnalysisCatalog{};
  if (model.phase == LiveModelPhase::Failed) prepared_task_.reset();
  model_error_ = std::move(error);
 }
 static event_type ModelEvent(LiveSnapshot observed, const std::string& error) {
  if (observed.model_phase == LiveModelPhase::Failed || !error.empty()) return LiveFailed{std::move(observed), visual_failure_detail({}, error)};
  return LiveChanged{std::move(observed)};
 }
 void PublishModel(LiveSnapshot observed, const std::string& error, int device) {
  if (observed.model_phase == LiveModelPhase::Failed) {
   common::logging::report_fatal("Live model", error);
   report_visual_worker_failure(diagnostics_, contracts::DiagnosticOwner::Live, device, error);
  }
  Publish(ModelEvent(std::move(observed), error));
 }
 void RestoreCrop(mmltk::frameworks::gpu::SystemImageRuntime& runtime) {
  std::scoped_lock lock(mutex_);
  if (!preview_ || !committed_) return;
  runtime.SelectOutput(committed_->pixels);
  state_.frame = committed_->metadata.frame;
  state_.document = committed_->metadata.document;
  preview_.reset();
 }
 enum class FinishReason { Stop, SourceEnded, MetadataRefusal };
 detail::VisualRuntimeOwner::Notification FinishCapture(mmltk::frameworks::gpu::SystemImageRuntime& runtime, LiveAlgorithm& algorithm, FinishReason reason) {
  worker_.SetOutputRetry(false);
  const auto& stopped = algorithm.Stop();
  LiveSource source;
  {
   std::scoped_lock lock(mutex_);
   source = state_.capture.source;
  }
  std::string detail = describe_capture_stop(stopped);
  if (detail.empty() && reason == FinishReason::SourceEnded) detail = "Live capture ended";
  if (!stopped.retirement.ok() || (source == LiveSource::VideoDevice && (!stopped.operation.ok() || reason == FinishReason::SourceEnded))) {
   if (reason == FinishReason::MetadataRefusal) detail = "Live metadata refusal cleanup failed: " + detail;
   if (reason == FinishReason::Stop) detail = "Live stop failed: " + detail;
   throw std::runtime_error(detail);
  }
  RestoreCrop(runtime);
  std::exception_ptr failure;
  if (!stopped.operation.ok() || reason == FinishReason::SourceEnded)
   failure = std::make_exception_ptr(std::runtime_error(detail));
  else if (reason == FinishReason::MetadataRefusal)
   failure = std::make_exception_ptr(contracts::InvalidIntentError("Live image metadata exceeds the aggregate publication capacity"));
  return [this, failure, reason] { Settle(failure, false, reason == FinishReason::Stop); };
 }
 detail::VisualRuntimeOwner::Notification Capture(mmltk::frameworks::gpu::SystemImageRuntime& runtime, const std::stop_token worker_stop) {
  auto* const algorithm = dynamic_cast<LiveAlgorithm*>(runtime.model());
  if (!algorithm) throw std::runtime_error("Live capture data plane is unavailable");
  std::stop_token run_stop;
  std::stop_source stop_source{std::nostopstate};
  {
   std::scoped_lock lock(mutex_);
   if (!state_.running || !capture_started_) return {};
   run_stop = run_stop_.get_token();
   stop_source = run_stop_;
  }
  std::stop_callback stopping(worker_stop, [stop_source]() mutable { static_cast<void>(stop_source.request_stop()); });
  if (run_stop.stop_requested()) return FinishCapture(runtime, *algorithm, FinishReason::Stop);
  ApplySettings(*algorithm, runtime.device());
  std::optional<LiveCropCommand> command;
  std::stop_source editing{std::nostopstate};
  {
   std::scoped_lock lock(mutex_);
   command = std::exchange(edit_, {});
   if (command) editing = edit_stop_;
  }
  backend::media::capture::Status status;
  if (command) {
   std::stop_callback stop_edit(run_stop, [&editing] { static_cast<void>(editing.request_stop()); });
   const auto prior = std::holds_alternative<backend::media::live::CancelLiveCrop>(*command) ? algorithm->CaptureFacts() : std::nullopt;
   if (!prior || !prior->crop_refusal) status = algorithm->Edit(*command, editing.get_token());
  }
  const auto capture = algorithm->CaptureFacts();
  if (!capture) return FinishCapture(runtime, *algorithm, FinishReason::SourceEnded);
  const auto& facts = *capture;
  bool changed_mapping;
  {
   std::scoped_lock lock(mutex_);
   changed_mapping = state_.capture.identity != facts.identity || state_.capture.committed != facts.committed || state_.capture.regions != facts.regions ||
                     state_.capture.source_extent != facts.source_extent || state_.capture.mode != facts.mode;
  }
  if (application_settings_ && changed_mapping && facts.mode == LiveCaptureMode::Processing)
   application_settings_->BindLiveProfile({facts.source, facts.identity, facts.source_extent, facts.committed});
  if (application_settings_ && command && status.ok() && !editing.stop_requested() && !facts.crop_refusal &&
      (std::holds_alternative<LiveCrop>(*command) || std::holds_alternative<backend::media::live::UndoLiveCrop>(*command))) {
   try {
    application_settings_->SaveLiveCrops(facts.admitted_placements());
   } catch (const std::exception& error) { status = {backend::media::capture::StatusCode::kInternalError, error.what()}; }
  }
  if (run_stop.stop_requested()) {
   static_cast<void>(worker_.NotifyContinuation());
   return {};
  }
  const auto model = algorithm->ModelState();
  std::optional<LiveSnapshot> capture_update, model_update;
  bool performance_changed = false;
  auto performance = model.performance;
  {
   std::scoped_lock lock(mutex_);
   if (editing.stop_requested() || state_.cancellation_requested) {
    static_cast<void>(worker_.NotifyContinuation());
    return {};
   }
   // Expire unselected reads on capture progress, even when a full DMA
   // pool prevents new analysis. A user-held product is independent.
   for (auto& sample : offered_)
    if (sample && (changed_mapping || !model.progress || !model.progress->admits(sample->arrival, sample->metadata.model_generation))) sample.reset();
   const bool capture_changed = state_.capture != facts || command;
   if (state_.capture.identity != facts.identity || state_.capture.committed != facts.committed || state_.capture.regions != facts.regions || state_.capture.source_extent != facts.source_extent) {
    producer_ = {};
    if (state_.capture.identity.session != facts.identity.session) {
     producer_watermark_ = {};
     receiver_timing_ = {};
    } else
     receiver_timing_.reset_processing();
   }
   if (capture_changed) {
    if (held_ && facts.mode != state_.capture.mode && (facts.mode == LiveCaptureMode::Editing || state_.capture.mode == LiveCaptureMode::Editing)) RequestView();
    if (facts.committed != state_.capture.committed && application_settings_) ScheduleGeometry();
    state_.capture = facts;
    state_.crop_pending = edit_.has_value();
   }
   const auto previous_performance = state_.performance;
   auto catalog_revision = catalog_revision_;
   auto observed_model = ObserveModel(model, catalog_revision);
   if (observed_model) {
    if (GenerationChanged(*observed_model)) {
     producer_ = {};
     receiver_timing_.reset_processing();
    }
    auto error = model.error;
    state_ = std::move(*observed_model);
    catalog_revision_ = catalog_revision;
    InstallModelMeaning(model, std::move(error));
   }
   producer_.merge_producer(performance);
   receiver_timing_.merge(performance);
   state_.performance = performance;
   performance_changed = performance != previous_performance;
   // Every published capture observation carries the current analyzer admission.
   // Keep distinct operation/model notifications and their error outcomes.
   if (capture_changed) {
    AdvanceRevision();
    capture_update = state_;
   }
   if (observed_model) {
    AdvanceRevision();
    model_update = state_;
   }
  }
  if (performance_changed) trace_live_performance(facts, performance);
  if (capture_update || model_update) {
   static_cast<void>(worker_.NotifyContinuation());
   return [this, capture_update = std::move(capture_update), model_update = std::move(model_update), status = std::move(status), withdrawn = editing.get_token(), error = model.error,
           device = runtime.device()]() mutable {
    if (capture_update && !withdrawn.stop_requested()) {
     if (!status.ok())
      Publish(event_type{LiveFailed{*capture_update, visual_failure_detail({}, status.message)}});
     else
      Publish(event_type{LiveChanged{*capture_update}});
    }
    if (model_update) PublishModel(std::move(*model_update), error, device);
   };
  }
  const auto performance_update = [&]() -> detail::VisualRuntimeOwner::Notification {
   if (!performance_changed) return {};
   LiveTelemetry event;
   {
    std::scoped_lock lock(mutex_);
    AdvanceRevision(false);
    event = static_cast<const LiveTelemetry&>(state_);
   }
   return [this, event] { PublishTelemetry(event); };
  };
  std::uint64_t selection_epoch;
  bool refresh_following{};
  bool hidden{};
  bool hold_next{};
  {
   std::lock_guard lock(mutex_);
   selection_epoch = selection_epoch_;
   hold_next = state_.hold == LiveHoldPhase::Next;
   hidden = held_ && facts.mode != LiveCaptureMode::Editing && !state_.crop_pending && held_attempt_ == state_.view.revision;
   if (!held_ && facts.mode == LiveCaptureMode::Processing) refresh_following = following_refresh_;
  }
  if (hidden) return performance_update();
  // Keep the selected image available while the receiver writes its reserved
  // replacement. Transparent semantic reuse belongs to that physical slot.
  mmltk::frameworks::gpu::SystemImageRuntime::CompletedOutput no_baseline;
  auto candidate = worker_.TryAcquireOutput(runtime, no_baseline);
  if (!candidate.valid()) {
   // A reader (for example Annotation) can outlive its offer. Never
   // let unselected history block the next output. The receiver has
   // already armed its retry on release of the first writable slot.
   {
    std::lock_guard lock(mutex_);
    for (auto& prior : offered_)
     if (prior != committed_) prior.reset();
   }
   diagnostics_.Emit([&] {
    return VisualDiagnosticFact{
     .system = contracts::DiagnosticOwner::Live,
     .operation = VisualDiagnosticOperation::FrameOutputBusy,
     .device = runtime.device(),
     .generation = runtime.OutputFacts().revision,
     .detail = facts.identity.session
    };
   });
   return performance_update();
  }
  LiveFrameId observed_screen_frame{};
  std::shared_ptr<const LivePublishedSample> selected;
  std::shared_ptr<const LivePolicyRead> rendered_policy;
  live::LiveViewRequest request;
  std::optional<LiveOutputGeometry> output;
  {
   std::lock_guard lock(mutex_);
   if (selection_epoch != selection_epoch_) return {};
   if (held_ && facts.mode != LiveCaptureMode::Editing && !state_.crop_pending && held_attempt_ != state_.view.revision) {
    selected = held_;
    rendered_policy = applied_policy_ ? applied_policy_ : (held_->selection ? held_->selection->request : nullptr);
    request = state_.view;
    held_attempt_ = request.revision;
    output = LiveOutputGeometry{held_->metadata.frame.extent, held_->metadata.capture, held_->metadata.model_generation, desired_display_, held_->arrival, held_->produced_ns};
   }
  }
  if (!selected)
   output = algorithm->AcquireOutput(facts.source == LiveSource::Screen && diagnostics_.valid() ? &observed_screen_frame : nullptr);
  else if (facts.source == LiveSource::Screen && diagnostics_.valid())
   observed_screen_frame = selected->analysis->frame();
  if (refresh_following) {
   {
    std::lock_guard lock(mutex_);
    refresh_following = selection_epoch == selection_epoch_ && std::exchange(following_refresh_, false);
   }
   if (refresh_following && !output) algorithm->RefreshFollowing();
  }
  if (!output) return performance_update();
  const auto extent = output->extent;
  if (!extent.valid() || extent.width > settings_.maximum_width || extent.height > settings_.maximum_height) throw std::runtime_error("Live output exceeds receiver capacity");
  const auto refuse_capacity = [this, selected, selection_epoch, view_revision = request.revision](std::string_view reason) -> detail::VisualRuntimeOwner::Notification {
   std::lock_guard lock(mutex_);
   if (state_.cancellation_requested || selection_epoch != selection_epoch_ || (selected && (state_.view.revision != view_revision || held_ != selected))) return {};
   reason = reason.substr(0, kVisualFailureByteCapacity);
   if (state_.view_failure == reason) return {};
   std::string failure_detail(reason);
   LiveFailed event{state_, failure_detail};
   event.snapshot.view_failure = failure_detail;
   AdvanceRevision(event.snapshot, true);
   const auto revision = event.snapshot.revision;
   detail::VisualRuntimeOwner::Notification notify = [this, event = std::move(event)]() mutable { Publish(std::move(event)); };
   state_.view_failure = std::move(failure_detail);
   state_.revision = state_.lifecycle_revision = revision;
   return notify;
  };
  const auto capacity_failure = [refuse_capacity](std::exception_ptr cause, LiveAlgorithm* unconsumed = nullptr) -> detail::VisualRuntimeOwner::Notification {
   std::string_view reason;
   try {
    std::rethrow_exception(cause);
   } catch (const std::bad_alloc&) { reason = "Live output storage is occupied"; } catch (const std::length_error& error) {
    reason = error.what();
   } catch (const frameworks::gpu::CudaError& error) {
    if (error.status() != cudaErrorMemoryAllocation) throw;
    reason = error.what();
   }
   if (unconsumed) unconsumed->DiscardOutput();
   return refuse_capacity(reason);
  };
  bool acquired = !selected;
  try {
   // Every retained semantic read holds an image slot. Thus this reusable pool
   // grows only with the image slots actually owned by this runtime and readers,
   // plus the unpublished replacement; it never accumulates per-frame products.
   auto available = std::ranges::find_if(analysis_slots_, [](const auto& slot) { return slot->idle.load(std::memory_order_acquire); });
   if (available == analysis_slots_.end()) available = analysis_slots_.insert(available, std::make_shared<AnalysisSlot>());
   auto frame_read = frameworks::gpu::DmaImageRead::Retain<AnalysisCheckout>(*available);
   (*available)->idle.store(false, std::memory_order_relaxed);
   std::shared_ptr<live::LiveAnalysisProduct> analysis{std::move(frame_read), &(*available)->product};
   bool captured = false;
   std::shared_ptr<frameworks::gpu::CaptureRead> checkout;
   if (qualification_ && facts.qualification_run && !selected && output->physical_capture && !output->capture.preview && output->capture.identity == facts.identity && output->binding.read &&
       output->binding.valid() && output->arrival.session == facts.identity.session) {
    checkout = qualification_->select(output->binding.pool(), {output->arrival.session, facts.identity.generation, output->arrival.ordinal, output->model_generation, candidate.revision()});
    output->binding.qualification = checkout;
   }
   std::exception_ptr render_refusal;
   if (selected) {
    try {
     if (!rendered_policy) return refuse_capacity("Selected Live analysis has no policy");
     algorithm->RenderHeld(runtime, candidate, *selected->analysis, *analysis, rendered_policy, request, output->display, run_stop);
     captured = true;
    } catch (const frameworks::gpu::ImageStreamExecutionFailure&) { throw; } catch (const frameworks::gpu::CudaContextFailure&) {
     throw;
    } catch (const frameworks::gpu::CudaError& e) {
     if (e.shared_failure()) throw;
     return refuse_capacity(e.what());
    } catch (const std::exception& e) { return refuse_capacity(e.what()); }
   } else
    captured = algorithm->Capture(runtime, candidate, *output, *analysis, render_refusal, run_stop);
   acquired = false;
   if (!captured || run_stop.stop_requested()) {
    static_cast<void>(worker_.NotifyContinuation());
    return {};
   }
   const auto refuse = [&](std::string reason) -> detail::VisualRuntimeOwner::Notification {
    if (selected) return refuse_capacity(std::move(reason));
    if (!output->model_generation) return FinishCapture(runtime, *algorithm, FinishReason::MetadataRefusal);
    algorithm->RejectModel(output->model_generation, std::move(reason));
    static_cast<void>(worker_.NotifyContinuation());
    return {};
   };
   if (render_refusal) return refuse(std::string(common::types::exception_message(render_refusal, {}, "Live analysis drawing failed")));
   if (!output->capture.preview && !analysis->ready()) throw std::runtime_error("Live capture did not complete its semantic product");
   auto frame = visual_frame({PresentationSourceKind::Live, 1U}, extent, candidate.revision());
   frame.content = {0U, 0U, extent.width, extent.height};
   const bool trace_metadata = common::logging::enabled(spdlog::level::trace);
   std::array<std::uint64_t, 4> metadata_stamps{};
   if (trace_metadata) metadata_stamps[0] = common::system::steady_clock_now_ns();
   std::optional<LiveImageMetadata> metadata;
   std::shared_ptr<LiveDocumentState> document;
   try {
    metadata = output->capture.preview ? std::optional{LiveImageMetadata{.frame = frame}} : project_live_metadata(frame, *analysis, output->display, bool(selected) || hold_next);
    if (metadata) {
     metadata->capture = output->capture;
     metadata->model_generation = output->model_generation;
    }
    if (trace_metadata) metadata_stamps[1] = common::system::steady_clock_now_ns();
    if (metadata && !output->capture.preview) {
     document = std::make_shared<LiveDocumentState>(frame);
     metadata->document = document->facts();
    }
    if (trace_metadata) metadata_stamps[2] = common::system::steady_clock_now_ns();
   } catch (const contracts::InvalidIntentError& failure) { return refuse(failure.what()); }
   if (!metadata) return refuse("Live image metadata exceeds the aggregate publication capacity");
   if (!visual_metadata_admitted(*metadata)) return refuse("Live image metadata exceeds the aggregate publication capacity");
   if (trace_metadata) {
    metadata_stamps[3] = common::system::steady_clock_now_ns();
    common::logging::observe("live", spdlog::level::trace, [&](auto& log) {
     log.trace(
      R"({{"event":"live.metadata.prepared","session":{},"ordinal":{},"publication":{},"projection_ns":{},"document_identity_ns":{},"preflight_ns":{},"candidates":{},"visible":{},"objects":{},"started_ns":{},"ended_ns":{}}})",
      output->arrival.session, output->arrival.ordinal, frame.revision, metadata_stamps[1] - metadata_stamps[0], metadata_stamps[2] - metadata_stamps[1], metadata_stamps[3] - metadata_stamps[2],
      analysis->decisions() ? analysis->decisions()->candidates.size() : 0, metadata->labels.size(), 0, metadata_stamps[0], metadata_stamps[3]);
    });
   }
   // Only the settled transfer alias ends here. Raw history and retained
   // detector completions still veto mutation until their own last read.
   output->binding = {};
   runtime.FinalizeWorkspace(candidate, {});
   auto install = [this, &runtime, algorithm, selection_epoch, run_stop, frame, observed_screen_frame, refuse_capacity, capacity_failure, checkout = std::move(checkout), identity = facts.identity,
                   selected = std::move(selected), analysis = std::move(analysis), request = std::move(request), metadata = std::move(metadata), document = std::move(document),
                   output = std::move(output),
                   rendered_policy = std::move(rendered_policy)](frameworks::gpu::SystemImageRuntime::OutputCandidate& prepared_output) mutable -> detail::VisualRuntimeOwner::Notification {
    if (run_stop.stop_requested() || prepared_output.revision() != frame.revision) return {};
    if (auto failure = prepared_output.refusal()) return refuse_capacity(common::types::exception_message(failure, {}, "Live edit rolled back"));
    try {
     const auto current = algorithm->CaptureFacts();
     if (!current || current->identity != identity) {
      static_cast<void>(worker_.NotifyContinuation());
      return {};
     }
     const auto& current_facts = *current;
     auto publication = output->capture.preview ? nullptr : std::make_shared<LivePublishedSample>();
     const bool following_analysis = !selected && !output->capture.preview && (output->model_generation || analysis->analyzed());
     auto latest_model = following_analysis ? algorithm->ModelState() : LiveModelState{};
     detail::VisualRuntimeOwner::Notification publish_frame;
     const live::LivePerformance* committed_performance = nullptr;
     {
      std::scoped_lock lock(mutex_);
      const bool held = state_.hold == LiveHoldPhase::Held;
      // While the receiver is holding a selection only an updated decision for
      // those exact source pixels may replace its displayed image. Crop previews
      // still use the independent editing surface.
      if (state_.cancellation_requested || (state_.crop_pending && !output->capture.preview)) return {};
      if (selection_epoch != selection_epoch_) {
       if (!held_) {
        following_refresh_ = true;
        static_cast<void>(worker_.NotifyContinuation());
       }
       return {};
      }
      if (selected && (!held || state_.capture.mode == LiveCaptureMode::Editing || held_ != selected || state_.view != request || metadata->view != request ||
                       metadata->capture_frame != selected->analysis->frame() || analysis->completion() != selected->analysis->completion() || !analysis->decisions() ||
                       analysis->decisions()->request != rendered_policy))
       return {};
      if (held && !output->capture.preview && !selected) return {};
      if (following_analysis && (!output->model_generation || latest_model.phase != LiveModelPhase::Ready || latest_model.generation != output->model_generation)) {
       static_cast<void>(worker_.NotifyContinuation());
       return {};
      }
      const auto commit = [&] {
       if (state_.completed_frames == std::numeric_limits<std::uint64_t>::max()) throw std::overflow_error("Live completed-frame counter exhausted");
       auto catalog_revision = catalog_revision_;
       auto view_sequence = view_sequence_;
       // The model can become Ready between the first observation and this completed frame.
       auto next = following_analysis ? ObserveModel(latest_model, catalog_revision) : std::nullopt;
       const bool model_changed = next.has_value();
       const bool reset_producer = next && GenerationChanged(*next);
       if (model_changed) {
        next->performance = latest_model.performance;
        if (!reset_producer) {
         producer_.merge_producer(next->performance);
         receiver_timing_.merge(next->performance);
        }
       }
       std::optional<event_type> ready;
       if (model_changed) {
        AdvanceRevision(*next, true);
        ready = ModelEvent(*next, latest_model.error);
       }
       const bool pin = publication && (held || (state_.hold == LiveHoldPhase::Next && analysis->analyzed()));
       const std::string_view failure = metadata->assist_failure;
       const bool lifecycle_changed = pin || state_.view_failure != failure;
       if (lifecycle_changed) {
        if (!next) next = state_;
        next->view_failure = failure;
       }
       auto observed = (next ? *next : state_).output();
       ++observed.completed_frames;
       observed.frame = frame;
       observed.document = metadata->document;
       AdvanceRevision(observed, false);
       if (next) next->InstallOutput(observed);
       if (publication) {
        publication->selection = selected ? selected->selection : analysis->decisions();
        if (selected)
         publication->model = selected->model;
        else if (output->model_generation)
         publication->model = next ? next->admitted_model : state_.admitted_model;
        if (publication->model && publication->model->generation != output->model_generation) publication->model.reset();
        publication->display = output->display;
        publication->arrival = selected ? selected->arrival : output->arrival;
        publication->produced_ns = output->produced_ns;
        publication->analysis = analysis;
        publication->document = std::move(document);
        publication->metadata = std::move(*metadata);
       }
       std::optional<LiveChanged> change;
       if (lifecycle_changed) {
        if (pin) SetHeldFacts(*next, *publication, !held, model_changed ? latest_model.catalog : catalog_, catalog_revision, view_sequence);
        AdvanceRevision(*next, true);
        change.emplace(LiveChanged{*next});
       }
       auto delivered = next ? next->output() : observed;
       detail::VisualRuntimeOwner::Notification notification = [this, ready = std::move(ready)]() mutable {
        // The exact product is already installed. Wake the native reader before
        // forwarding any model transition or scalar control observation.
        Publish(frame_output_);
        if (ready) Publish(std::move(*ready));
        if (frame_change_) {
         frame_change_->snapshot.performance = frame_output_.performance;
         Publish(std::move(*frame_change_));
         frame_change_.reset();
        } else
         PublishTelemetry(frame_output_);
       };
       // Publication is now fully prepared. Move its pixels, logical state and selection together.
       static_assert(std::is_nothrow_move_assignable_v<LiveSnapshot> && std::is_nothrow_move_constructible_v<CropPreview>);
       // This is the last admission point after controller/settings waits
       // and metadata allocation. An analyzed following product has one
       // validated source, generation and exact paired semantic checkout.
       // The reader is atomic. No controller lock re-enters the analyzer.
       const auto* completion = following_analysis && publication ? ProducerCompletion(*publication, current_facts) : nullptr;
       if (following_analysis) {
        if (!latest_model.progress || !output->arrival.session || !output->arrival.ordinal) return;
        if (!completion || publication->metadata.frame != frame || publication->metadata.capture_frame != completion->frame() || completion->generation() != output->model_generation ||
            !publication->selection || publication->selection->frame != completion->frame() || publication->selection->model != completion->generation() ||
            publication->selection->source.lock() != completion->candidates())
         return;
        const auto source = completion->arrival();
        if (source.session != output->arrival.session || source.ordinal != output->arrival.ordinal || source.session != completion->capture_frame().session ||
            !latest_model.progress->admits(output->arrival, output->model_generation))
         return;
       }
       auto pixels = runtime.CommitFinalizedOutput(std::move(prepared_output));
       if (completion && checkout)
        checkout->committed({completion->capture_frame().session, completion->capture().identity.generation, completion->arrival().ordinal, completion->generation(), frame.revision});
       const auto product_ns = common::system::steady_clock_now_ns();
       frame_change_ = std::move(change);
       frame_output_ = std::move(delivered);
       publish_frame = std::move(notification);
       auto& event_performance = frame_output_.performance;
       if (reset_producer) {
        producer_ = {};
        receiver_timing_.reset_processing();
       }
       if (next)
        state_ = std::move(*next);
       else
        state_.InstallOutput(observed);
       catalog_revision_ = catalog_revision;
       view_sequence_ = view_sequence;
       if (model_changed) InstallModelMeaning(latest_model, std::move(latest_model.error));
       live::performance::DisplayTiming::DetectorEnd detector{};
       if (publication) {
        preview_.reset();
        publication->pixels = std::move(pixels);
        // Reserve the newest publication before the browser reads its metadata.
        offered_.back().reset();
        committed_ = std::move(publication);
        const bool observe_held = selected && live::performance::AnalysisMeasurement::configured() && state_.admitted_model && state_.admitted_model->generation == output->model_generation;
        if (observe_held) completion = ProducerCompletion(*committed_, current_facts);
        if (completion) {
         const auto source_sequence = completion->capture_frame().sequence;
         if (!selected && source_sequence > producer_watermark_) {
          producer_watermark_ = source_sequence;
          producer_.add(completion->produced_ns(), common::system::steady_clock_now_ns());
          producer_.merge_producer(state_.performance);
          committed_performance = &event_performance;
         }
         if (completion->detector().valid() && completion->arrival() == output->arrival) detector = {completion->detector().end_ns, completion->detector().end_estimated()};
        }
        if (pin) InstallHeld(committed_, !held);
       } else {
        preview_.emplace(std::move(pixels), std::move(*metadata));
       }
       receiver_timing_.committed({output->arrival, frame.revision, product_ns, output->model_generation, output->produced_ns, peer_}, detector, !selected);
       common::logging::observe("live", spdlog::level::trace, [&](auto& log) {
        log.trace(
         R"({{"event":"live.product.committed","session":{},"ordinal":{},"publication":{},"model":{},"arrival_ns":{},"product_ns":{},"detector_end_ns":{},"detector_estimated":{},"following":{}}})",
         output->arrival.session, output->arrival.ordinal, frame.revision, output->model_generation, output->arrival.monotonic_ns, product_ns, detector.ns, detector.estimated, !selected);
       });
       receiver_timing_.merge(state_.performance);
       event_performance = state_.performance;
      };
      if (application_settings_) {
       const auto& decisions = analysis->decisions();
       const bool matching = applied_policy_ && applied_policy_->edit_revision == state_.policy_revision && (!(decisions || output->model_generation) || output->display == applied_display_) &&
                             (!decisions || (decisions->request && decisions->request->SameReceipt(*applied_policy_) && decisions->view == state_.view));
       if (!matching || !application_settings_->PublishForLiveSettings(applied_policy_->settings_version, applied_display_, applied_enabled_, commit)) {
        settings_changed_ = true;
        if (selected)
         RequestView();
        else
         following_refresh_ = true;
        static_cast<void>(worker_.NotifyContinuation());
        return {};
       }
      } else
       commit();
     }
     if (!publish_frame) {
      static_cast<void>(worker_.NotifyContinuation());
      return {};
     }
     if (committed_performance) trace_live_performance(current_facts, *committed_performance);
     if (observed_screen_frame.session)
      common::logging::observe("live", spdlog::level::trace, [&](auto& log) {
       log.trace(R"({{"event":"live.screen.published","session":{},"frame":{},"revision":{},"generation":{},"receiver_slots":{},"committed_ns":{}}})", observed_screen_frame.session,
        observed_screen_frame.sequence, frame.revision, output->model_generation, analysis_slots_.size(),
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
      });
     diagnostics_.Emit([&] {
      return VisualDiagnosticFact{
       .system = contracts::DiagnosticOwner::Live,
       .operation = VisualDiagnosticOperation::FrameCompleted,
       .device = runtime.device(),
       .generation = runtime.OutputFacts().revision,
       .value = observed_screen_frame.sequence,
       .detail = observed_screen_frame.session
      };
     });
     return publish_frame;
    } catch (...) {
     if (!prepared_output.valid()) throw;
     return capacity_failure(std::current_exception());
    }
   };
   if (!candidate.pending()) return install(candidate);
   worker_.DeferPublication(runtime, std::move(candidate), std::move(install));
   return {};
  } catch (...) { return capacity_failure(std::current_exception(), acquired ? algorithm : nullptr); }
  // CLEANUP-OFF: Live and Predict separately snapshot their own mutex-protected state; borrowing is already shared. The detector span includes this preceding closing delimiter.
 }
 [[nodiscard]] mmltk::frameworks::gpu::BorrowedImageProductReadView BorrowFrame() const {
  VisualFrame committed;
  {
   std::scoped_lock lock(mutex_);
   if (!state_.frame.valid()) return {};
   committed = state_.frame;
  }
  return borrow_matching_visual_product(committed, worker_);
 }
 // CLEANUP-ON
 static void AdvanceView(LiveSnapshot& state, std::uint64_t& sequence) {
  const auto next = contracts::next_compute_generation(sequence);
  if (!next) throw std::overflow_error("Live view revision exhausted");
  state.view.revision = sequence = *next;
  state.view_failure.clear();
 }
 void SetHeldFacts(
  LiveSnapshot& state, const LivePublishedSample& sample, bool initial, const backend::ml::runtime::AnalysisCatalog& active_catalog, std::uint64_t& catalog_revision, std::uint64_t& view_sequence) {
  state.hold = LiveHoldPhase::Held;
  state.held_frame = sample.metadata.frame;
  if (!initial) return;
  state.held_selection = common::types::advance_monotonic_identity(hold_sequence_);
  if (sample.selection) {
   const auto& catalog = sample.selection->policy->catalog;
   state.held_catalog = state.catalog.revision && active_catalog == catalog ? state.catalog : CatalogFact(catalog, catalog_revision);
  }
  state.view = {.revision = sample.metadata.view.revision};
  if (sample.metadata.view.preview.view != live::LiveAssistView::Off ||
      (application_settings_ && sample.selection && sample.selection->request &&
       (sample.display != desired_display_ || sample.selection->request->settings_version != sampled_settings_version_ || sample.selection->request->edit_revision != state.policy_revision)))
   AdvanceView(state, view_sequence);
 }
 void InstallHeld(const std::shared_ptr<const LivePublishedSample>& sample, bool initial) noexcept {
  held_ = sample;
  held_attempt_ = held_->metadata.view.revision;
  if (initial) {
   hold_sequence_ = state_.held_selection;
   if (!application_settings_) desired_display_ = held_->display;
   static_cast<void>(worker_.NotifyContinuation());
  }
 }
 void Pin(const std::shared_ptr<const LivePublishedSample>& sample, bool initial) {
  SetHeldFacts(state_, *sample, initial, catalog_, catalog_revision_, view_sequence_);
  InstallHeld(sample, initial);
 }
 void ReleaseHold() {
  offered_ = {};
  following_refresh_ |= bool(held_);
  held_.reset();
  state_.hold = LiveHoldPhase::Following;
  settings_changed_ = true;
  state_.view = {};
  state_.view_failure.clear();
  state_.held_frame.reset();
  state_.held_selection = 0;
  state_.held_catalog.reset();
  state_.assist_result.reset();
  state_.assist_pending = false;
  ++selection_epoch_;
 }
 void RequestView(bool following = false) {
  if (!held_ && !following) return;
  AdvanceView(state_, view_sequence_);
  settings_changed_ = true;
  static_cast<void>(worker_.NotifyContinuation());
 }
 live::performance::DisplayTiming receiver_timing_;
 live::performance::CompletionWindow producer_;
 std::uint64_t producer_watermark_{};
 // The serial worker delivers this prepared notification before its next capture.
 LiveOutputObservation frame_output_{};
 std::optional<LiveChanged> frame_change_;
 std::shared_ptr<const LivePublishedSample> committed_, held_;
 // Keep the offers in flight between drawing and dispatching a Hold
 // click. Alias existing reads and leave one receiver slot for replacement.
 std::array<std::shared_ptr<const LivePublishedSample>, LiveAlgorithm::kReceiverSlots - 1U> offered_{};
 std::uint64_t held_attempt_{};
 std::uint64_t hold_sequence_{}, view_sequence_{}, sampled_settings_version_{};
 std::shared_ptr<const LivePolicyRead> applied_policy_;
 live::LiveDisplaySettings desired_display_{}, applied_display_{};
 bool applied_enabled_{}, following_refresh_{};
 std::uint64_t selection_epoch_{};
 // The receiver is the only checkout thread. Frame-specific control blocks
 // let weak reads expire even while a slot is reused for a later frame.
 struct AnalysisSlot final {
  live::LiveAnalysisProduct product;
  std::atomic_bool idle{true};
 };
 struct AnalysisCheckout final {
  explicit AnalysisCheckout(std::shared_ptr<AnalysisSlot> storage) noexcept : slot(std::move(storage)) {}
  AnalysisCheckout(const AnalysisCheckout&) = delete;
  AnalysisCheckout& operator=(const AnalysisCheckout&) = delete;
  std::shared_ptr<AnalysisSlot> slot;
  ~AnalysisCheckout() {
   slot->product.Reset();
   slot->idle.store(true, std::memory_order_release);
  }
 };
 std::vector<std::shared_ptr<AnalysisSlot>> analysis_slots_;
 VisualDeviceSettings settings_;
 SettingsSystem* application_settings_ = nullptr;
 std::shared_ptr<frameworks::gpu::CaptureQualification> qualification_;
 ModelSystem* model_ = nullptr;
 DatasetSystem* dataset_ = nullptr;
 std::mutex policy_edits_;
 std::optional<LivePolicyCandidate> preview_policy_;
 std::optional<live::LivePolicyMutation> last_preview_edit_;
 std::vector<live::LiveAssistLayer> confirmed_layers_;
 std::uint64_t confirmed_version_{};
 void ConfirmedVersion(const LivePolicyCandidate& installed) {
  if (confirmed_version_ != installed.version) {
   confirmed_layers_ = installed.policy.layers;
   confirmed_version_ = installed.version;
  }
 }
 bool AdmitsSeeds(const live::LiveDetectionPolicy& draft, const live::LiveDetectionPolicy& next) const {
  for (const auto& layer : next.layers) {
   if (layer.recipe.seeds.empty()) continue;
   const auto allowed = [&](const auto& history, bool restoring) {
    const auto found = std::ranges::find(history, layer.id, &live::LiveAssistLayer::id);
    if (found == history.end() || found->binding != layer.binding) return false;
    if (restoring && (found->domain != layer.domain || found->outside_domain != layer.outside_domain || found->recipe.color != layer.recipe.color || found->recipe.edge != layer.recipe.edge ||
                      found->recipe.connectivity != layer.recipe.connectivity || found->recipe.connected != layer.recipe.connected || found->recipe.closed_only != layer.recipe.closed_only))
     return false;
    // Removal and ordered restoration are allowed only within this layer's
    // established recipe. Extra, reordered, or transferred clicks need a pick.
    auto pos = found->recipe.seeds.begin();
    for (const auto& seed : layer.recipe.seeds) {
     pos = std::find(pos, found->recipe.seeds.end(), seed);
     if (pos == found->recipe.seeds.end()) return false;
     ++pos;
    }
    return true;
   };
   if (!allowed(draft.layers, false) && !allowed(confirmed_layers_, true)) return false;
  }
  return true;
 }
 const SystemEventSink<event_type> events_;
 std::atomic_bool visual_events_failed_{};
 VisualDiagnosticSink diagnostics_{};
 mutable std::mutex mutex_;
 std::string review_destination_;
 bool review_match_resize_{};
 LiveSnapshot state_;
 bool capture_started_ = false;
 std::string model_error_;
 contracts::ModelProgress preparation_progress_;
 std::optional<backend::models::rfdetr::ModelTask> prepared_task_;
 std::optional<backend::models::rfdetr::DeploymentArtifactFact> prepared_precision_;
 std::condition_variable settled_;
 std::stop_source run_stop_;
 std::uint64_t peer_{};
 std::optional<LiveCropCommand> edit_;
 std::stop_source edit_stop_{std::nostopstate};
 struct CropPreview {
  frameworks::gpu::SystemImageRuntime::CompletedOutput pixels;
  LiveImageMetadata metadata;
 };
 std::optional<CropPreview> preview_;
 backend::media::capture::SourceRate rate_cap_{};
 LiveNativeConfiguration configuration_;
 int admitted_device_;
 bool shutting_down_{};
 LiveVideoDevicesChanged devices_;
 std::condition_variable_any discovery_ready_;
 detail::VisualRuntimeOwner worker_;
 std::jthread discovery_;
 std::condition_variable_any geometry_ready_;
 bool reset_geometry_{}, start_collection_{};
 std::uint64_t geometry_request_{}, catalog_revision_{};
 backend::ml::runtime::AnalysisCatalog catalog_;
 std::jthread geometry_worker_;
};
void LiveSystem::ObservePresentation(LivePresentationFeedback feedback) {
 LiveTelemetry event;
 {
  std::scoped_lock lock(impl_->mutex_);
  if (!impl_->state_.running || !feedback.peer_epoch || feedback.peer_epoch != impl_->peer_) return;
  auto& performance = impl_->state_.performance;
  const auto previous = performance.timing;
  const auto now = common::system::steady_clock_now_ns();
  common::logging::observe("live", spdlog::level::trace, [&](auto& log) {
   log.trace(
    R"({{"event":"live.presentation.clock","session":{},"revision":{},"texture":{},"surface":{},"publication":{},"status":{},"stamp_ns":{},"first_observed_ns":{},"last_observed_ns":{},"received_ns":{}}})",
    feedback.capture_session, feedback.product_revision, feedback.texture, feedback.surface, feedback.publication, static_cast<unsigned>(feedback.status), feedback.monotonic_ns,
    feedback.first_observed_ns, feedback.last_observed_ns, now);
  });
  impl_->receiver_timing_.presented(previous, feedback, now);
  impl_->receiver_timing_.merge(performance);
  if (performance.timing == previous) return;
  impl_->AdvanceRevision(false);
  event = static_cast<const LiveTelemetry&>(impl_->state_);
 }
 impl_->PublishTelemetry(event);
}
LiveSystem::LiveSystem(const VisualDeviceSettings settings, LiveRuntimeFactory factory, SystemEventSink<event_type> events, VisualDiagnosticSink diagnostics, SettingsSystem* application_settings,
 ModelSystem* model, LiveNativeConfiguration configuration, DatasetSystem* dataset)
    : impl_(std::make_unique<Impl>(settings, std::move(factory), std::move(events), diagnostics, application_settings, model, std::move(configuration), dataset)) {}
LiveSystem::~LiveSystem() = default;
LiveVideoDevicesChanged LiveSystem::RefreshVideoDevices() { return impl_->RefreshVideoDevices(); }
void LiveSystem::SettingsChanged() noexcept { impl_->SettingsChanged(); }
LiveSnapshot LiveSystem::Start(const LiveStart request) {
 // CLEANUP-IGNORE: Live facade forwarding preserves its domain-specific Start endpoint.
 return impl_->Start(request);
}
LiveSnapshot LiveSystem::EditPolicy(backend::media::live::LivePolicyEdit edit) {
 namespace live = backend::media::live;
 if (!impl_->application_settings_) throw contracts::UnavailableError("Live policy settings are unavailable");
 LiveSnapshot result;
 {
  std::scoped_lock ordered(impl_->policy_edits_);
  std::uint64_t peer;
  {
   std::scoped_lock lock(impl_->mutex_);
   if (impl_->shutting_down_) throw contracts::UnavailableError("Live is shutting down");
   peer = impl_->peer_;
  }
  auto installed = impl_->application_settings_->live_policy_candidate();
  if (edit.version != installed.version) throw contracts::BusyError("Live policy edit is stale");
  const bool preview = edit.delivery == live::LiveEditDelivery::Preview;
  const bool commit = edit.delivery == live::LiveEditDelivery::Commit || edit.delivery == live::LiveEditDelivery::Apply;
  if (!preview && !commit && edit.delivery != live::LiveEditDelivery::Cancel) throw contracts::InvalidIntentError("Invalid Live policy delivery");
  auto candidate = installed;
  {
   std::scoped_lock lock(impl_->mutex_);
   impl_->ConfirmedVersion(installed);
   const bool drafted = impl_->preview_policy_ && impl_->preview_policy_->version == installed.version;
   if (drafted) candidate.policy = impl_->preview_policy_->policy;
   const bool release = drafted && edit.delivery == live::LiveEditDelivery::Commit && impl_->last_preview_edit_ == edit.mutation;
   if ((preview || edit.delivery == live::LiveEditDelivery::Commit) && !release) {
    const auto& prior = drafted ? impl_->preview_policy_->policy : installed.policy;
    auto mutation = edit.mutation;
    if (drafted && commit && impl_->last_preview_edit_) {
     std::visit([&]<class Edit>(Edit& releasing) {
      if constexpr (std::derived_from<Edit, live::LiveOrderedEdit>) {
       const auto* previous = std::get_if<Edit>(&*impl_->last_preview_edit_);
       if (!previous || previous->operation != releasing.operation || previous->index != releasing.index) return;
       if constexpr (std::same_as<Edit, live::LiveSeedEdit>)
        if (previous->layer != releasing.layer) return;
       if (releasing.operation == live::LiveListOperation::Move) releasing.index = previous->destination;
       if (releasing.operation == live::LiveListOperation::Insert && previous->value && releasing.value) {
        if constexpr (requires { releasing.value->id; }) {
         if (previous->value->id != releasing.value->id) return;
        }
        if constexpr (requires { releasing.value->key; }) {
         if (previous->value->key != releasing.value->key) return;
        }
        releasing.operation = live::LiveListOperation::Replace;
       }
      }
     }, mutation);
    }
    if (!contracts::apply_live_policy_edit(candidate.policy, mutation) || !impl_->AdmitsSeeds(prior, candidate.policy))
     throw contracts::InvalidIntentError("Live policy requires a valid edit and confirmed seeds");
   }
  }
  if (commit) installed = impl_->application_settings_->PublishLivePolicy(candidate);
  std::scoped_lock lock(impl_->mutex_);
  if (preview && peer != impl_->peer_) throw contracts::BusyError("Live preview peer changed");
  if (preview)
   impl_->last_preview_edit_ = std::move(edit.mutation);
  else if (commit)
   impl_->confirmed_version_ = installed.version;
  else
   impl_->confirmed_layers_ = installed.policy.layers;
  impl_->InstallPolicyReceipt(preview ? std::optional{std::move(candidate)} : std::nullopt);
  result = impl_->state_;
 }
 impl_->Publish(LiveChanged{result});
 return result;
}
LivePolicyRead LiveSystem::Impl::EffectivePolicy() const {
 if (!application_settings_) return {};
 // Freeze the preview and its revision while sampling installed Settings.
 // This read only takes the Settings state lock. Persistence and notification
 // run outside that lock, so a writer can finish or notify Live independently.
 std::scoped_lock lock(mutex_);
 return PolicyFromInstalled(application_settings_->live_policy_candidate());
}
LiveSaveGeometry LiveSystem::Impl::ResolveSaveGeometry(const contracts::LiveSaveSelection& selected) const {
 namespace live = backend::media::live;
 using backend::imaging::resample::ImageResizeMode;
 const auto& preferences = selected.format;
 LiveSaveGeometry result{.source = selected.source, .explicit_bin = selected.explicit_bin, .size = preferences.size};
 const auto fail = [&](std::string_view why) {
  result.phase = LiveSaveGeometryPhase::Failed;
  result.detail = why.substr(0, kVisualFailureByteCapacity);
  return result;
 };
 if (preferences.size == live::LiveSaveSize::Capture && !selected.crop.valid()) {
  result.detail = "Waiting for a committed capture crop";
  return result;
 }
 std::optional<backend::data::CompiledImageGeometry> bin;
 if (selected.source.available) {
  try {
   if (!dataset_) throw contracts::UnavailableError("Compiled dataset inspection is unavailable");
   bin = dataset_->ReadImageGeometry(selected.source.compiled_source);
  } catch (const std::exception& error) {
   if (preferences.size == live::LiveSaveSize::MatchDataset || preferences.resize == live::LiveResizePreference::MatchDataset) return fail(error.what());
   result.detail = std::string_view(error.what()).substr(0, kVisualFailureByteCapacity);
  }
 }
 if (bin) result.bin_extent = bin->extent;
 switch (preferences.resize) {
  case live::LiveResizePreference::MatchDataset: result.resize = bin ? bin->resize : ImageResizeMode::Letterbox; break;
  case live::LiveResizePreference::Letterbox: result.resize = ImageResizeMode::Letterbox; break;
  case live::LiveResizePreference::Stretch: result.resize = ImageResizeMode::Stretch; break;
 }
 switch (preferences.size) {
  case live::LiveSaveSize::MatchDataset:
   if (!bin) return fail("Select an existing compiled dataset or choose Capture or Custom size");
   result.extent = bin->extent;
   break;
  case live::LiveSaveSize::Capture: result.extent = selected.crop; break;
  case live::LiveSaveSize::Custom: result.extent = preferences.custom; break;
 }
 if (!result.extent.valid() || result.extent.width > backend::data::MAX_IMAGE_EXTENT || result.extent.height > backend::data::MAX_IMAGE_EXTENT)
  return fail("Save dimensions are outside the compiled dataset range");
 result.phase = LiveSaveGeometryPhase::Ready;
 return result;
}
LivePolicyRead LiveSystem::EffectivePolicy() const { return impl_->EffectivePolicy(); }
LiveSaveGeometry LiveSystem::ResolveSaveGeometry(const contracts::LiveSaveSelection& selected) const { return impl_->ResolveSaveGeometry(selected); }
LiveCatalogPage LiveSystem::ReadCatalog(LiveCatalogCursor cursor) const {
 LiveCatalogFact fact;
 std::shared_ptr<const backend::data::catalog::ClassCatalog> admitted;
 {
  std::lock_guard lock(impl_->mutex_);
  if (impl_->state_.held_catalog && impl_->state_.held_catalog->revision == cursor.revision) {
   fact = *impl_->state_.held_catalog;
   admitted = impl_->held_->selection->policy->catalog.catalog;
  } else {
   fact = impl_->state_.catalog;
   admitted = impl_->catalog_.catalog;
  }
 }
 if (!cursor.revision || cursor.revision != fact.revision) throw contracts::BusyError("Live catalog revision expired");
 if (cursor.row >= fact.rows) throw contracts::InvalidIntentError("Live catalog row outside admission");
 LiveCatalogPage page{.cursor = cursor};
 std::uint32_t end{};
 if (fact.domain == backend::data::catalog::ClassReferenceDomain::Foreground) {
  const auto& catalog = *admitted;
  const auto& schema = catalog.keypoints(cursor.row);
  page.key = live::LiveCompiledPolicy::Key(catalog, cursor.row);
  page.color = annotation_class_color(cursor.row, catalog.size());
  // At most 16 UTF-8 names plus 16 values from each other canonical schema column.
  // A maximum-width individual class can span any number of replies.
  frameworks::reflection::visit_materialized_members<backend::data::catalog::ClassKeypointSchema>([&]<class Member>(const auto&) {
   const auto& values = schema.*Member::pointer;
   end = std::max(end, static_cast<std::uint32_t>(values.size()));
   if (cursor.offset < values.size()) {
    auto& part = page.schema.*Member::pointer;
    part.assign(values.begin() + cursor.offset, values.begin() + std::min<std::size_t>(values.size(), cursor.offset + 16));
   }
  });
 }
 if (cursor.offset && (cursor.offset >= end || cursor.offset % 16)) throw contracts::InvalidIntentError("Invalid Live schema page offset");
 if (cursor.offset + 16 < end)
  page.next = LiveCatalogCursor{cursor.revision, cursor.row, cursor.offset + 16};
 else if (cursor.row + 1 < fact.rows)
  page.next = LiveCatalogCursor{cursor.revision, cursor.row + 1, 0};
 return page;
}
LiveSnapshot LiveSystem::StartCollection() { return impl_->Collection(true); }
LiveSnapshot LiveSystem::StopCollection() { return impl_->Collection(false); }
std::optional<live::LiveSampleIdentity> LiveSystem::SavedIdentity(const LiveAnalysisRead& read) const {
 if (!read.valid()) return {};
 return impl_->configuration_.samples->Find(read.analysis().completion());
}
LiveSnapshot LiveSystem::Keep(VisualFrame frame) {
 auto read = ReadAnalysis(frame);
 if (!read.valid() || !read.image().valid() || !read.model() || !read.selection() || !read.analysis().completion() || read.model()->generation != read.analysis().completion()->generation())
  throw contracts::UnavailableError("The selected Live training sample has expired");
 // The verified publication retains the original crop and device mask allocation even
 // when its clean receiver copy migrated to another GPU.
 try {
  (void)impl_->configuration_.samples->Keep(read.analysis().completion(), read.selection());
 } catch (const live::LiveSampleBusy& error) { throw contracts::BusyError(error.what()); }
 std::lock_guard lock(impl_->mutex_);
 impl_->state_.collection = impl_->configuration_.samples->state();
 impl_->AdvanceRevision();
 return impl_->state_;
}
LiveSnapshot LiveSystem::Hold(LiveHoldRequest request) {
 std::lock_guard lock(impl_->mutex_);
 if (impl_->shutting_down_ || !impl_->state_.running || impl_->state_.cancellation_requested) throw contracts::UnavailableError("Live capture must be active to hold a sample");
 if (request.frame) {
  const auto& frame = *request.frame;
  const bool current = impl_->state_.frame == frame && impl_->committed_ && impl_->committed_->metadata.frame == frame;
  auto sample = current ? impl_->committed_ : nullptr;
  if (!current && impl_->state_.hold == LiveHoldPhase::Following && !impl_->state_.crop_pending && impl_->state_.capture.mode == LiveCaptureMode::Processing) {
   for (const auto& prior : impl_->offered_)
    if (prior && prior->metadata.frame == frame && prior->metadata.capture.identity == impl_->state_.capture.identity && impl_->committed_ &&
        prior->metadata.model_generation == impl_->committed_->metadata.model_generation)
     sample = prior;
  }
  const bool available = frame.valid() && sample && sample->pixels.valid() && sample->analysis->analyzed();
  common::logging::observe("live", spdlog::level::debug, [&](auto& log) {
   const auto& offered = impl_->offered_;
   const auto oldest = std::find_if(offered.rbegin(), offered.rend(), [](const auto& offer) { return bool(offer); });
   log.debug(R"({{"event":"live.hold.request","session":{},"requested":{},"current":{},"offered":{},"previous":{},"oldest":{},"available":{}}})", impl_->state_.capture.identity.session,
    frame.revision, impl_->state_.frame.revision, offered[0] ? offered[0]->metadata.frame.revision : 0U, offered[1] ? offered[1]->metadata.frame.revision : 0U,
    oldest != offered.rend() ? (*oldest)->metadata.frame.revision : 0U, available);
  });
  if (!available) throw contracts::BusyError("The drawn Live analysis has expired");
  const auto& displayed = sample->analysis->decisions();
  if (sample->selection != displayed) {
   auto exact = std::make_shared<LivePublishedSample>(*sample);
   exact->selection = displayed;
   sample = std::move(exact);
   if (current) impl_->committed_ = sample;
  }
  impl_->ReleaseHold();
  impl_->Pin(sample, true);
  // Publish the exact selected detection again if a newer image is already
  // installed. The existing held renderer preserves pixel and catalog identity.
  if (!current) impl_->RequestView();
 } else {
  impl_->ReleaseHold();
  impl_->state_.hold = LiveHoldPhase::Next;
 }
 impl_->AdvanceRevision();
 static_cast<void>(impl_->worker_.NotifyContinuation());
 return impl_->state_;
}
LiveSnapshot LiveSystem::Resume() {
 std::lock_guard lock(impl_->mutex_);
 impl_->ReleaseHold();
 impl_->AdvanceRevision();
 static_cast<void>(impl_->worker_.NotifyContinuation());
 return impl_->state_;
}
LiveSnapshot LiveSystem::PreviewAssist(LivePreviewRequest request) {
 std::scoped_lock lock(impl_->mutex_);
 const bool selected = impl_->held_
                        ? impl_->held_->metadata.frame == request.frame
                        : impl_->committed_ && impl_->committed_->analysis && impl_->committed_->analysis->analyzed() &&
                           request.binding.matches(spatial_binding(impl_->committed_->metadata.capture)) && !impl_->state_.crop_pending && impl_->state_.capture.mode != LiveCaptureMode::Editing;
 if (!selected || impl_->state_.policy_revision != request.edit_revision) throw contracts::BusyError("Live preview selection expired");
 if (impl_->state_.view.preview != request.preview || !impl_->state_.view_failure.empty()) {
  impl_->state_.view.preview = std::move(request.preview);
  impl_->RequestView(true);
  impl_->AdvanceRevision();
  static_cast<void>(impl_->worker_.NotifyContinuation());
 }
 return impl_->state_;
}
LiveSnapshot LiveSystem::AssistClick(LiveAssistClick click) {
 if (!impl_->application_settings_) throw contracts::UnavailableError("Live policy settings unavailable");
 std::scoped_lock ordered(impl_->policy_edits_);
 const auto read = EffectivePolicy();
 const auto found = std::ranges::find(read.policy.layers, click.layer, &live::LiveAssistLayer::id);
 if (click.policy_version != read.settings_version || click.edit_revision != read.edit_revision || found == read.policy.layers.end()) throw contracts::BusyError("Live assist layer or draft expired");
 std::lock_guard lock(impl_->mutex_);
 const auto sample = impl_->committed_;
 if (impl_->shutting_down_ || !sample || !sample->analysis || !sample->analysis->analyzed() || impl_->state_.crop_pending || impl_->state_.capture.mode == LiveCaptureMode::Editing)
  throw contracts::UnavailableError("Live assist image unavailable");
 const auto binding = spatial_binding(sample->metadata.capture);
 if (!click.binding.matches(binding) || click.held_selection != impl_->state_.held_selection || click.frame.source != sample->metadata.frame.source)
  throw contracts::BusyError("Live assist capture selection changed");
 if (impl_->state_.assist_pending) throw contracts::BusyError("Live assist click pending");
 const auto epoch = impl_->selection_epoch_;
 if (click.x >= sample->metadata.frame.extent.width || click.y >= sample->metadata.frame.extent.height || (found->binding && !found->binding->matches(binding)))
  throw contracts::InvalidIntentError("Live assist click is outside its bound crop");
 // Retain before releasing the system lock. Output recycling and preview
 // publication cannot invalidate this asynchronous read.
 auto pixels = sample->pixels;
 if (!pixels.valid()) throw contracts::UnavailableError("Live assist image unavailable");
 std::vector<backend::imaging::raster::AssistInstance> detections;
 if (click.seed && found->detection_domain) {
  const auto& completion = sample->analysis->completion();
  if (!completion) throw contracts::UnavailableError("Live assist detections unavailable");
  const auto policy = impl_->configuration_.policies->Resolve(std::make_shared<LivePolicyRead>(read), completion->catalog(), binding);
  policy->DetectionDomain(found->id, sample->analysis->regions(), detections);
 }
 if (!impl_->worker_.SubmitOrdered([this, click, epoch, binding, pixels = std::move(pixels), layer = *found, detections = std::move(detections)](
                                    auto& runtime, std::stop_token stop) mutable -> detail::VisualRuntimeOwner::Notification {
  LiveAssistClickResult result{.request = click};
  try {
   auto* algorithm = dynamic_cast<LiveAlgorithm*>(runtime.model());
   if (!algorithm) throw contracts::UnavailableError("Live assist engine is unavailable");
   result = algorithm->PickAssist(click, layer, binding, pixels.Borrow(), detections, stop);
  } catch (const frameworks::gpu::ImageStreamExecutionFailure&) { throw; } catch (const frameworks::gpu::CudaContextFailure&) {
   throw;
  } catch (const frameworks::gpu::CudaError& e) {
   if (e.shared_failure()) throw;
   result.detail = e.what();
  } catch (const std::exception& e) { result.detail = e.what(); }
  std::scoped_lock completion_order(impl_->policy_edits_);
  std::lock_guard guard(impl_->mutex_);
  if (impl_->selection_epoch_ != epoch) return {};
  impl_->state_.assist_pending = false;
  auto installed = impl_->application_settings_->live_policy_candidate();
  const bool current = impl_->committed_ && spatial_binding(impl_->committed_->metadata.capture) == binding && impl_->state_.held_selection == click.held_selection &&
                       installed.version == click.policy_version && impl_->state_.policy_revision == click.edit_revision;
  if (!current) {
   result.eligible = false;
   result.swatch.reset();
   result.detail = "Capture mapping or assist draft changed";
  }
  if (current && (result.eligible || result.swatch)) {
   impl_->ConfirmedVersion(installed);
   if (impl_->preview_policy_ && impl_->preview_policy_->version == installed.version) installed.policy = impl_->preview_policy_->policy;
   const auto target = std::ranges::find(installed.policy.layers, click.layer, &live::LiveAssistLayer::id);
   if (target == installed.policy.layers.end()) throw std::logic_error("Validated Live assist layer disappeared");
   bool changed = result.swatch.has_value();
   if (result.swatch) {
    target->recipe.color.swatch = *result.swatch;
    target->recipe.color.enabled = true;
   } else {
    target->binding = binding;
    live::LiveSeedEdit seed;
    seed.layer = click.layer;
    seed.index = static_cast<std::uint16_t>(target->recipe.seeds.size());
    seed.value = backend::imaging::AssistSeed{*click.seed, click.x, click.y, click.shape};
    changed = contracts::apply_live_policy_edit(installed.policy, seed);
   }
   if (changed) {
    const auto& confirmed = *std::ranges::find(installed.policy.layers, click.layer, &live::LiveAssistLayer::id);
    auto history = std::ranges::find(impl_->confirmed_layers_, click.layer, &live::LiveAssistLayer::id);
    if (history == impl_->confirmed_layers_.end()) {
     std::erase_if(impl_->confirmed_layers_, [&](const auto& item) { return std::ranges::find(installed.policy.layers, item.id, &live::LiveAssistLayer::id) == installed.policy.layers.end(); });
     impl_->confirmed_layers_.push_back(confirmed);
    } else
     *history = confirmed;
    impl_->last_preview_edit_.reset();
    impl_->InstallPolicyReceipt(std::move(installed));
   } else {
    result.eligible = false;
    result.detail = "Live assist seed capacity reached";
   }
  }
  if (result.detail.size() > kVisualFailureByteCapacity) result.detail.resize(kVisualFailureByteCapacity);
  impl_->state_.assist_result = std::move(result);
  impl_->AdvanceRevision();
  auto snapshot = impl_->state_;
  return [this, snapshot = std::move(snapshot)] { impl_->Publish(LiveChanged{snapshot}); };
 }))
  throw contracts::UnavailableError("Live assist worker unavailable");
 impl_->state_.assist_pending = true;
 impl_->state_.assist_result.reset();
 impl_->AdvanceRevision();
 return impl_->state_;
}
LiveSnapshot LiveSystem::BeginCropEdit() { return impl_->Edit(backend::media::live::BeginLiveCrop{}); }
LiveSnapshot LiveSystem::ApplyCrop(LiveCrop crop) { return impl_->Edit(crop); }
LiveSnapshot LiveSystem::UndoCrop(backend::media::live::LiveGeometryIdentity identity) { return impl_->Edit(backend::media::live::UndoLiveCrop{identity}); }
LiveSnapshot LiveSystem::CancelCropEdit() { return impl_->Edit(backend::media::live::CancelLiveCrop{}); }
LiveSnapshot LiveSystem::Stop() noexcept {
 // CLEANUP-IGNORE: Live facade forwarding preserves its domain-specific Stop result.
 return impl_->Stop();
}
void LiveSystem::WaitForCaptureStop() noexcept { impl_->WaitForCaptureStop(); }
void LiveSystem::Shutdown() noexcept { impl_->Shutdown(); }
bool LiveSystem::stopped() const noexcept { return impl_->stopped(); }
LiveSnapshot LiveSystem::snapshot() const { return impl_->snapshot(); }
VisualSourceObservation LiveSystem::ObserveSource() const {
 std::scoped_lock lock(impl_->mutex_);
 return visual_source::Observe(impl_->state_);
}
// CLEANUP-IGNORE: Live forwards its sealed source API to its own owner and the existing shared renderer.
std::optional<LiveImageMetadata> LiveSystem::ImageSnapshot(const VisualFrame& frame) const {
 std::optional<LiveImageMetadata> result;
 static_cast<void>(VisitImageMetadata(frame, [&](const LiveImageMetadata& metadata) {
  result.emplace(metadata);
  return true;
 }));
 return result;
}
bool LiveSystem::VisitImageMetadata(const VisualFrame& frame, const std::function_ref<bool(const LiveImageMetadata&)> visit) const {
 // CLEANUP-OFF: Image metadata admits a CropPreview; analysis admits only retained inference samples. Only the held lookup and owner lock are shared scaffolding.
 if (!frame.valid()) return false;
 std::shared_ptr<const LivePublishedSample> sample;
 std::optional<LiveImageMetadata> preview;
 {
  std::scoped_lock lock(impl_->mutex_);
  if (impl_->held_ && impl_->held_->metadata.frame == frame)
   sample = impl_->held_;
  else {
   // CLEANUP-ON
   if (impl_->state_.frame != frame) return false;
   if (impl_->preview_ && impl_->preview_->metadata.frame == frame && impl_->preview_->pixels.valid())
    preview = impl_->preview_->metadata;
   else
    sample = impl_->committed_;
  }
 }
 if (preview) return visit(*preview);
 if (!sample || sample->metadata.frame != frame || !sample->pixels.valid() || !visit(sample->metadata)) return false;
 if (sample->metadata.analyzed && sample->analysis->completion() && sample->selection) {
  std::lock_guard lock(impl_->mutex_);
  auto& offered = impl_->offered_;
  if (impl_->peer_ && impl_->state_.running && !impl_->state_.cancellation_requested && impl_->state_.hold == LiveHoldPhase::Following &&
      impl_->state_.capture.identity == sample->metadata.capture.identity && (!offered[0] || offered[0]->metadata.frame.revision < frame.revision)) {
   // Encoding may finish after a newer commit. Count that commit
   // against the same budget until its own offer arrives.
   const auto end = offered.end() - (impl_->committed_ != sample);
   std::move_backward(offered.begin(), end - 1, end);
   offered[0] = std::move(sample);
  }
 }
 return true;
}
VisualDocumentRead LiveSystem::BorrowDocument(const VisualFrame& frame) const { return ReadAnalysis(frame).TakeDocument(); }
VisualTrainingDocumentRead LiveSystem::BorrowHeldTrainingDocument(const VisualFrame& frame) const {
 auto read = ReadAnalysis(frame);
 if (!read.valid()) return {};
 VisualTrainingDocumentRead result;
 const auto& completion = read.analysis().completion();
 const auto& selection = read.selection();
 if (read.sample_->document && read.model() && completion && read.model()->generation == completion->generation() && selection && selection->policy && selection->request) {
  std::lock_guard lock(impl_->mutex_);
  if (read.sample_ == impl_->held_ && impl_->state_.held_selection) {
   const auto& capture = completion->capture();
   const auto& geometry = impl_->state_.save_geometry;
   VisualTrainingSource facts{
    .document = read.sample_->document->facts(),
    .frame = completion->frame(),
    .model = completion->generation(),
    .hold = impl_->state_.held_selection,
    .policy_revision = selection->policy->revision,
    .settings_version = selection->request->settings_version,
    .edit_revision = selection->request->edit_revision,
    .capture = spatial_binding(capture),
    .original = SavedIdentity(read),
    .artifact = completion->catalog().artifact ? completion->catalog().artifact->path.string() : std::string{},
    .destination = impl_->review_destination_,
    .bin = geometry.bin_extent ? geometry.source.compiled_source : std::string{},
    .size = geometry.size,
    .target = geometry.size == live::LiveSaveSize::Capture ? VisualExtent{capture.sampled.width, capture.sampled.height} : geometry.extent,
    .resize = geometry.resize,
    .save_error = geometry.phase == LiveSaveGeometryPhase::Ready ? std::string{}
                  : geometry.detail.empty()                      ? "Save geometry is unavailable"
                                                                 : geometry.detail
   };
   if (const auto& catalog = impl_->state_.held_catalog; catalog && !catalog->save_error.empty()) facts.save_error = catalog->save_error;
   facts.save_error.resize(std::min<std::size_t>(512, facts.save_error.size()));
   result.materialize = [completion, selection, facts = std::move(facts), match_resize = impl_->review_match_resize_ && geometry.bin_extent.has_value()](std::uint64_t hold) {
    if (!hold || hold != facts.hold) throw contracts::InvalidIntentError("The held training selection changed");
    return refine_document(live::LiveTrainingSample(completion, selection), facts, match_resize);
   };
  }
 }
 result.exact = std::move(read).TakeDocument();
 return result;
}
mmltk::frameworks::gpu::BorrowedImageProductReadView LiveSystem::BorrowFrame() const { return impl_->BorrowFrame(); }
LiveAnalysisRead LiveSystem::ReadAnalysis(const VisualFrame& frame) const {
 if (!frame.valid()) return {};
 std::shared_ptr<const LivePublishedSample> sample;
 {
  std::scoped_lock lock(impl_->mutex_);
  common::logging::observe("live", spdlog::level::debug, [&](auto& log) {
   log.debug(R"({{"event":"live.source.borrow.request","requested":{},"requested_clean":{},"current":{},"held":{},"committed":{},"running":{},"editing":{}}})", frame.revision, frame.clean_revision,
    impl_->state_.frame.revision, impl_->held_ ? impl_->held_->metadata.frame.revision : 0U, impl_->committed_ ? impl_->committed_->metadata.frame.revision : 0U, impl_->state_.running,
    impl_->state_.capture.mode == LiveCaptureMode::Editing);
  });
  if (impl_->held_ && impl_->held_->metadata.frame == frame)
   sample = impl_->held_;
  else {
   if (impl_->state_.frame != frame || (impl_->state_.running && impl_->state_.capture.mode == LiveCaptureMode::Editing)) return {};
   sample = impl_->committed_;
  }
 }
 if (!sample || sample->metadata.frame != frame || !sample->analysis) return {};
 auto image = sample->pixels.Borrow();
 common::logging::observe("live", spdlog::level::debug, [&](auto& log) {
  log.debug(R"({{"event":"live.source.borrow.pixels","requested":{},"planes":{},"revision":{},"matches":{}}})", frame.revision, image.plane_count(),
   image.valid() && image.plane_count() ? image.plane(0U).revision() : 0U, visual_product_matches_frame(frame, image));
 });
 image = borrow_matching_visual_product(frame, std::move(image));
 if (!image.valid()) return {};
 return {std::move(sample), std::move(image)};
}
mmltk::frameworks::gpu::BorrowedImageWorkspace LiveSystem::BorrowWorkspace() const { return impl_->worker_.BorrowWorkspace(); }
mmltk::frameworks::gpu::ImageWorkspaceObservation LiveSystem::ObserveWorkspace() const { return impl_->worker_.ObserveWorkspace(); }
void LiveSystem::RequestWorkspace(VisualWorkspaceRequest request) { impl_->worker_.RequestWorkspace(std::move(request)); }
}  // namespace mmltk::controller
namespace mmltk::controller {
void LiveSystem::Input(WorkspaceMouse mouse) {
 std::scoped_lock lock(impl_->mutex_);
 if (impl_->worker_.stopped()) throw contracts::UnavailableError("Live input is unavailable");
 impl_->input_.Accept(std::move(mouse), PresentationSourceKind::Live);
}
void LiveSystem::SetInputPeer(std::uint64_t epoch) {
 std::optional<LiveSnapshot> update;
 {
  std::scoped_lock lock(impl_->mutex_);
  const auto previous = std::exchange(impl_->peer_, epoch);
  impl_->input_.SetPeer(epoch);
  if (previous == epoch) return;
  impl_->offered_ = {};
  ++impl_->selection_epoch_;
  const bool view_changed = impl_->state_.view.preview.view != live::LiveAssistView::Off || (impl_->held_ && impl_->state_.view != impl_->held_->metadata.view);
  if (view_changed) {
   impl_->state_.view.preview = {};
   impl_->RequestView(true);
  }
  const bool display_changed = impl_->receiver_timing_.retire_peer(common::system::steady_clock_now_ns());
  if (display_changed) impl_->receiver_timing_.merge(impl_->state_.performance);
  const bool invalidated = display_changed || view_changed || impl_->preview_policy_ || impl_->state_.assist_pending || impl_->state_.assist_result;
  impl_->state_.assist_pending = false;
  impl_->state_.assist_result.reset();
  if (impl_->preview_policy_) {
   impl_->confirmed_version_ = 0;
   impl_->confirmed_layers_.clear();
   impl_->InstallPolicyReceipt(std::nullopt);
  } else if (invalidated)
   impl_->AdvanceRevision();
  if (previous && impl_->state_.running && !impl_->state_.cancellation_requested && (impl_->state_.crop_pending || !impl_->state_.capture.crop_refusal))
   impl_->QueueEdit(backend::media::live::CancelLiveCrop{});
  if (invalidated) update = impl_->state_;
 }
 if (update) impl_->Publish(LiveChanged{std::move(*update)});
}
}  // namespace mmltk::controller
