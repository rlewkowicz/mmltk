#include <array>
#include "backend/imaging/raster/skeleton_projection.h"
#include "backend/imaging/sampling.h"
#include "controller/presentation/visual/annotation_palette.h"
#include "backend/imaging/raster/image_containment.h"
#include "prediction_preview.h"
#include "backend/ml/runtime/backend_factory.h"
#include "frameworks/gpu/memory/pinned_host_buffer.h"
#include "backend/imaging/raster/chw_image.h"
#include "backend/models/rfdetr/contract/prediction_limits.h"
#include "backend/models/rfdetr/contract/class_layout.h"
#include "frameworks/gpu/cuda/cuda_high_water_allocation.h"
#include "frameworks/gpu/image/image_failure.h"
#include "controller/contracts/workspace/annotation.h"
#include <cuda.h>
#include <cuda_runtime_api.h>
#include <algorithm>
#include <atomic>
#include <stdexcept>
#include <mutex>
#include <utility>
#include <cstring>
#include <cmath>
#include <limits>
import mmltk.backend.imaging.raster;

namespace mmltk::controller::detail {
/// Supplies isolated execution, allocation and terminal custody for preview frames.
namespace gpu = mmltk::frameworks::gpu;
/// Provides pixel conversion and semantic overlay drawing operations.
namespace raster = mmltk::backend::imaging::raster;
/// Names prediction and keypoint records captured from RF-DETR.
namespace rfdetr = mmltk::backend::models::rfdetr;

namespace {
/// Raises the CUDA diagnostic when a preview operation fails.
void checked(cudaError_t status) {
  if (status != cudaSuccess)
    throw std::runtime_error(cudaGetErrorString(status));
}

/// Describes one skeleton within the packed joint projection.
using SkeletonSpan = raster::SkeletonProjection;

/// Appends joint projections after validating keypoint and visibility counts against the category
/// schema.
void append_skeleton(std::vector<std::uint32_t>& words, std::vector<SkeletonSpan>& spans,
                     const rfdetr::Prediction& prediction,
                     const mmltk::backend::data::catalog::ClassCatalog& catalog, int classes,
                     bool ground_truth) {
  if (prediction.keypoints.empty())
    return;
  const auto& schema = catalog.keypoints(prediction.class_reference);
  if (schema.names.size() != prediction.keypoints.size() ||
      (!prediction.keypoint_visibility.empty() &&
       prediction.keypoint_visibility.size() != prediction.keypoints.size()))
    throw std::invalid_argument("preview joint schema differs from the semantic product");
  auto span = raster::append_skeleton_projection(
      words, schema,
      [&](std::size_t joint) {
        const auto& point = prediction.keypoints[joint];
        return raster::SkeletonSample{point.x, point.y, ground_truth ? 1.0F : point.confidence,
                                      rfdetr::keypoint_covariance(point)};
      },
      ground_truth ? std::span{prediction.keypoint_visibility}
                   : std::span<const mmltk::backend::data::catalog::KeypointVisibility>{});
  const auto colors = raster::category_colors(std::array{prediction.class_reference}, classes);
  std::copy_n(colors.begin(), span.color.size(), span.color.begin());
  span.score = prediction.score;
  span.ground_truth = ground_truth;
  spans.push_back(span);
}

/// Rejects slot capacities outside one through 63 frames.
std::size_t preview_slot_count(std::size_t slots) {
  if (slots == 0U || slots > PredictionPreviewComposition::kMaximumFrames)
    throw std::invalid_argument("preview slot capacity is outside its bound");
  return slots;
}
}  // namespace

gpu::DeviceContext CreatePredictionPreviewContext(
    const gpu::DeviceExecution& execution,
    const std::shared_ptr<gpu::TerminalCudaRetirementOwner>& retirement, gpu::CudaContextApi api) {
  if (!retirement)
    throw std::invalid_argument("prediction preview retirement authority is unavailable");
  auto lease = gpu::ReserveTerminalCudaLease(*retirement);
  auto candidate = std::make_shared<std::optional<gpu::DeviceContext>>();

  /// Retains partial context construction if restoring the caller fails.
  struct Construction final {
    /// Borrows the emergency slot reserved before context creation.
    gpu::TerminalCudaRetirementLease& lease;
    /// Keeps the isolated receiver accessible to the restoration failure handler.
    std::shared_ptr<std::optional<gpu::DeviceContext>>& candidate;
  } construction{lease, candidate};

  if (cuInit(0U) != CUDA_SUCCESS)
    throw std::runtime_error("prediction CUDA initialization failed");
  gpu::CudaContextScope scope({&construction,
                               [](void* owner) noexcept {
                                 auto& value = *static_cast<Construction*>(owner);
                                 auto retained = value.candidate;
                                 std::move(value.lease)
                                     .Install(gpu::TerminalCudaCustody::Share(std::move(retained)),
                                              cudaErrorUnknown);
                               }},
                              api);
  scope.Run([&] {
    candidate->emplace(execution.device, gpu::cuda_image_copy_backend(),
                       gpu::DeviceContextMode::Isolated, execution.placement.numa_node, execution);
  });
  return **candidate;
}

/// Owns one captured frame's raw data, annotations and reusable rendering storage.
struct PredictionPreviewFrame::State final {
  /// Retains receiver context, context operations and incoming source ownership.
  explicit State(const gpu::DeviceContext& receiver, gpu::CudaContextApi api,
                 std::shared_ptr<void> source)
      : context(receiver), context_api(api), source_custody(std::move(source)) {}

  /// Grows device capacity in bytes after retrying outstanding allocation cleanup.
  void Reserve(std::size_t bytes) {
    if (bytes <= capacity)
      return;
    checked(storage.RetryPending(cudaFree).failure);
    checked(storage.ReplaceDeviceBytes(capacity, bytes).failure);
  }

  /// Excludes overlapping reuse and composition of this frame slot.
  std::mutex mutex;
  /// Isolated device context receiving pixels for visualization.
  gpu::DeviceContext context;
  /// Selects and restores caller contexts during capture and drawing.
  gpu::CudaContextApi context_api;
  /// Retains the current source device for transfer and event settlement.
  std::optional<gpu::DeviceContext> source_context;
  /// Keeps a proposed replacement context alive during source rebinding.
  std::optional<gpu::DeviceContext> candidate_source_context;
  /// Signals that incoming source operations precede receiver drawing.
  cudaEvent_t source_ready = nullptr;
  /// Records pending source work that must be settled or stream-ordered before the slot is reused.
  bool source_recorded = false;
  /// Identifies the layout of captured model pixels.
  enum class Pixels {
    /// Stores separate channel planes of floating-point samples.
    ChwFloat,
    /// Stores three packed eight-bit channels per pixel.
    Rgb8
  };
  /// Selects the conversion path for the captured source.
  Pixels pixels = Pixels::ChwFloat;
  /// Borrows packed host RGB data until the deferred upload.
  const std::uint8_t* rgb8 = nullptr;
  /// Registers local staging pages with the CUDA driver.
  decltype(&cuMemHostRegister) register_host = &cuMemHostRegister;
  /// Submits asynchronous copies from pinned frame staging.
  decltype(PredictionPreviewPool::TransferOperations::upload) upload = &cudaMemcpyAsync;
  /// Converts planar float input to the clean RGBA plane.
  decltype(&raster::chw_float_to_rgba) convert = &raster::chw_float_to_rgba;
  /// Converts packed byte input to the clean RGBA plane.
  decltype(&raster::rgb8_to_rgba) convert_rgb8 = &raster::rgb8_to_rgba;
  /// Determines NUMA locality for staging pages.
  mmltk::common::system::ExecutionPlacement placement;
  /// Pins decoded host pixels through their delayed transfer.
  std::shared_ptr<void> decoded_source;
  /// Reuses registered pages for RGB, mask and joint uploads.
  std::unique_ptr<gpu::PinnedHostBuffer> pinned;
  /// Preserves source resources until the transfer can be safely retired.
  std::shared_ptr<void> source_custody;
  /// Latches CUDA failure preventing safe slot reuse.
  std::atomic<cudaError_t> unsafe{cudaSuccess};
  /// Owns one reusable device allocation for pixels, annotations and scratch.
  gpu::CudaHighWaterAllocation<void*> storage;
  /// Current device storage capacity in bytes.
  std::size_t capacity = 0U;
  /// Logical width and height of the captured image in pixels.
  VisualExtent extent;
  /// Byte offset of prediction box coordinates within device storage.
  std::size_t boxes_offset{};
  /// Byte offset of the per-prediction confidence values.
  std::size_t confidences_offset{};
  /// Byte offset of integer category references.
  std::size_t labels_offset{};
  /// Byte offset of the predicted mask payload.
  std::size_t masks_offset{};
  /// Byte offset of per-instance visualization colors.
  std::size_t colors_offset{};
  /// Byte offset of packed predicted keypoint data.
  std::size_t keypoints_offset{};
  /// Byte offset of joint counts for individual detections.
  std::size_t keypoint_counts_offset{};
  /// Device bytes occupied by the admitted keypoint plane.
  std::size_t keypoint_bytes = 0;
  /// Holds packed projection data for deferred skeleton upload.
  std::vector<std::uint32_t> skeleton_words;
  /// Describes individual skeletons and their rendering attributes.
  std::vector<SkeletonSpan> skeletons;
  /// Byte offset assigned to uploaded skeleton words.
  std::size_t skeleton_offset = 0;
  /// Indicates that prediction masks are available to render.
  bool masks = false;
  /// Bounds the class references used in this frame.
  int category_count = 0;
  /// Retains category names and joint schemas through visual publication.
  std::shared_ptr<const mmltk::backend::data::catalog::ClassCatalog> catalog;
  /// Stores captured model detections for documents and overlays.
  std::vector<rfdetr::Prediction> predictions;
  /// Stores reference annotations for validation comparisons.
  std::vector<rfdetr::Prediction> ground_truth;
  /// Holds encoded reference mask runs until upload.
  std::vector<std::uint32_t> ground_truth_runs;
  /// Stores reference colors for complementary layer rendering.
  std::vector<std::uint8_t> ground_truth_colors;
  /// Byte offset of encoded ground-truth mask data.
  std::size_t ground_truth_offset = 0;
  /// Byte offset of temporary drawing storage.
  std::size_t scratch_offset = 0;
  /// Indicates that extended composition storage was admitted during capture.
  bool composition = false;
  /// Clears pitched semantic pixels before overlay rendering.
  decltype(&cudaMemset2DAsync) clear_semantic = &cudaMemset2DAsync;
  /// Serial distinguishing successive captures that reuse the same frame object.
  std::uint64_t capture = 0U;

  /// Tracks reusable drawing work and its governing overlay choices.
  struct Preparation final {
    /// Indicates that clean pixels have been prepared.
    bool clean = false;
    /// Records whether the semantic layer has been rendered.
    bool semantic = false;
    /// Marks reference mask runs already uploaded.
    bool ground_truth = false;
    /// Identifies reusable category color data.
    bool colors = false;
    /// Tracks completed transfer of packed skeleton projections.
    bool skeletons = false;
    /// Captures the overlay choices associated with prepared pixels.
    PredictionPreviewComposition::Options options;
  };

  /// Records preparation completed by a settled composition.
  Preparation prepared;
  /// Stages preparation changes until the enclosing submission succeeds.
  Preparation pending;
};

PredictionPreviewFrame::PredictionPreviewFrame(
    const gpu::DeviceContext& context, std::shared_ptr<gpu::TerminalCudaRetirementOwner> retirement,
    std::shared_ptr<void> source, gpu::CudaContextApi api)
    : retirement_(std::move(retirement)) {
  auto lease = retirement_->Reserve();
  if (!lease)
    throw std::runtime_error("prediction preview retirement admission is closed");
  lease_ = std::move(*lease);
  // No GPU work occurs until this exact partially initialized state is retainable.
  state_ = std::make_shared<State>(context, api, std::move(source));
}

gpu::CudaContextScope PredictionPreviewFrame::ContextScope() const noexcept {
  return gpu::CudaContextScope(
      {const_cast<PredictionPreviewFrame*>(this),
       [](void* owner) noexcept {
         static_cast<PredictionPreviewFrame*>(owner)->RetainUnsafe(cudaErrorUnknown);
       }},
      state_->context_api);
}

gpu::CudaContextScope PredictionPreviewFrame::CompositionScope() const noexcept {
  // The enclosing submission has already reserved custody of this actual state
  // and every other participant. A context failure marks it for that aggregate.
  return gpu::CudaContextScope(
      {state_.get(),
       [](void* owner) noexcept { static_cast<State*>(owner)->unsafe.store(cudaErrorUnknown); }},
      state_->context_api);
}

PredictionPreviewFrame::~PredictionPreviewFrame() {
  if (!state_ || state_->unsafe != cudaSuccess)
    return;
  try {
    auto scope = ContextScope();
    scope.Run([&] {
      if (state_->source_ready) {
        state_->source_context->Bind();
        if (state_->source_recorded)
          checked(cudaEventSynchronize(state_->source_ready));
        checked(cudaEventDestroy(state_->source_ready));
        state_->source_ready = nullptr;
      }
      if (state_->source_context) {
        state_->source_context->Bind();
        state_->source_custody.reset();
        state_->decoded_source.reset();
      }
      state_->context.Bind();
      state_->source_context.reset();
      checked(state_->storage.ReleaseAll([](void* address) noexcept { return cudaFree(address); })
                  .failure);
      if (state_->pinned && state_->pinned->ReleaseSettled() != CUDA_SUCCESS)
        throw std::runtime_error("prediction pinned release failed");
      state_->pinned.reset();
    });
  } catch (const gpu::CudaContextFailure& error) {
    if (error.terminal())
      RetainUnsafe(cudaErrorUnknown);
  } catch (...) {
    RetainUnsafe(cudaErrorUnknown);
  }
  // The callback's state stays alive until explicit restoration has finished.
}

void PredictionPreviewFrame::RetainUnsafe(cudaError_t failure) const noexcept {
  // The frame's transaction lock (or sole-owner destruction) serializes installation.
  if (state_->unsafe.exchange(failure) == cudaSuccess) {
    auto retained = state_;
    std::move(lease_).Install(gpu::TerminalCudaCustody::Share(std::move(retained)), failure);
  }
}

std::span<const rfdetr::Prediction> PredictionPreviewFrame::ground_truth() const noexcept {
  return state_->ground_truth;
}

std::span<const rfdetr::Prediction> PredictionPreviewFrame::predictions() const noexcept {
  return state_->predictions;
}

std::span<const std::string> PredictionPreviewFrame::classes() const noexcept {
  return state_->catalog->names();
}

const mmltk::backend::data::catalog::ClassCatalog& PredictionPreviewFrame::catalog()
    const noexcept {
  return *state_->catalog;
}

int PredictionPreviewFrame::class_count() const noexcept {
  return state_->category_count;
}

VisualSkeleton PredictionPreviewFrame::Skeleton(const rfdetr::Prediction& prediction,
                                                bool ground_truth) const {
  VisualSkeleton result;
  if (prediction.keypoints.empty())
    return result;
  result.schema = state_->catalog->keypoints(prediction.class_reference);
  if (result.schema.names.size() != prediction.keypoints.size())
    throw std::invalid_argument("visual joint schema is unavailable");
  result.joints.reserve(prediction.keypoints.size());
  for (std::size_t index = 0; index < prediction.keypoints.size(); ++index) {
    const auto& point = prediction.keypoints[index];
    VisualKeypoint joint{.point = {point.x, point.y}, .confidence = point.confidence};
    joint.Sanitize();
    if (ground_truth)
      joint.visibility = prediction.keypoint_visibility.empty()
                             ? mmltk::backend::data::catalog::KeypointVisibility::Visible
                             : prediction.keypoint_visibility.at(index);
    const auto covariance = rfdetr::keypoint_covariance(point);
    if (std::ranges::all_of(covariance, [](float value) { return std::isfinite(value); }))
      joint.covariance = covariance;
    result.joints.push_back(joint);
  }
  return result;
}

std::shared_ptr<const VisualDocument> PredictionPreviewFrame::Document(
    contracts::WorkspaceResource resource, std::uint32_t frame_index, bool ground_truth) const {
  auto document = std::make_shared<VisualDocument>();
  document->BindResource(resource);
  document->scene.frame_width = static_cast<std::uint16_t>(state_->extent.width);
  document->scene.frame_height = static_cast<std::uint16_t>(state_->extent.height);
  document->scene.frame_ready = true;
  document->scene.frame_index = frame_index;
  document->SetCatalog(*state_->catalog);
  document->scene.palette = annotation_class_palette(state_->catalog->size());
  const auto& predictions = ground_truth ? state_->ground_truth : state_->predictions;
  auto masks = std::make_shared<std::vector<rfdetr::EncodedMask>>();
  masks->reserve(predictions.size());
  for (const auto& prediction : predictions) {
    // Raw output slots retain display metadata but have no editable class meaning.
    if (prediction.class_domain != mmltk::backend::data::catalog::ClassReferenceDomain::Foreground)
      continue;
    contracts::AnnotationObject object;
    object.name = contracts::AnnotationText::From(
        "object " + std::to_string(document->scene.objects.size() + 1U));
    object.category = static_cast<std::uint16_t>(prediction.class_reference);
    object.box = {{prediction.bbox_xyxy[0], prediction.bbox_xyxy[1]},
                  {prediction.bbox_xyxy[2], prediction.bbox_xyxy[3]}};
    object.mask.present = prediction.has_mask;
    const auto skeleton = Skeleton(prediction, ground_truth);
    const auto joints = skeleton.Annotations();
    document->AppendSourceObject(
        std::move(object),
        prediction.has_mask
            ? mmltk::backend::imaging::sampling::rle_support_bounds(
                  std::span{prediction.mask.runs}, prediction.mask.width, prediction.mask.height)
            : std::array<float, 4>{},
        joints);
    masks->push_back(prediction.mask);
  }
  document->read_mask = [masks](std::size_t index, VisualDocument::MaskScratch&) {
    return [masks, index](float x, float y) {
      if (index >= masks->size() || !(x >= 0 && x < 1 && y >= 0 && y < 1))
        return false;
      const auto& mask = (*masks)[index];
      const auto offset =
          static_cast<std::uint32_t>(y * static_cast<float>(mask.height)) * mask.width +
          static_cast<std::uint32_t>(x * static_cast<float>(mask.width));
      const auto after = std::ranges::upper_bound(mask.runs, offset, {},
                                                  &std::pair<std::uint32_t, std::uint32_t>::first);
      if (after == mask.runs.begin())
        return false;
      const auto& run = *std::prev(after);
      return offset - run.first < run.second;
    };
  };
  return document;
}

PredictionPreviewPool::PredictionPreviewPool(gpu::DeviceExecution execution,
                                             gpu::DeviceContext context)
    : PredictionPreviewPool(std::move(execution), std::move(context), {}) {
}

PredictionPreviewPool::PredictionPreviewPool(
    gpu::DeviceExecution execution, gpu::DeviceContext context, TransferOperations operations,
    std::shared_ptr<gpu::TerminalCudaRetirementOwner> retirement, std::size_t slots)
    : operations_(operations),
      execution_(std::move(execution)),
      context_(std::move(context)),
      retirement_(retirement ? std::move(retirement)
                             : std::make_shared<gpu::TerminalCudaRetirementOwner>(
                                   preview_slot_count(slots) + 1U)),
      slots_(preview_slot_count(slots)) {
  if (!retirement_->admission_open())
    throw std::runtime_error("prediction preview retirement admission is closed");
  if (!operations_.wait || !operations_.copy || !operations_.record || !operations_.settle ||
      !operations_.register_host || !operations_.upload || !operations_.clear_semantic ||
      !operations_.convert || !operations_.convert_rgb8 || !operations_.source_context ||
      !operations_.context_api.get || !operations_.context_api.set)
    throw std::invalid_argument("prediction transfer operations are incomplete");
  // Compatibility follows the retained context, device and execution owner.
  // A backend decorating CUDA operations does not create a different context.
  context_.ValidateSelection(execution_.device, {}, gpu::DeviceContextMode::Isolated,
                             execution_.placement.numa_node, execution_);
}

std::shared_ptr<const PredictionPreviewFrame> PredictionPreviewPool::Capture(
    rfdetr::PredictionPixels pixels, std::span<const rfdetr::Prediction> predictions,
    const mmltk::backend::ml::runtime::AnalysisAnnotationStorage& annotations,
    std::shared_ptr<const mmltk::backend::data::catalog::ClassCatalog> catalog, int classes,
    std::span<const rfdetr::Prediction> ground_truth, bool composition) {
  if (!retirement_->admission_open())
    throw std::runtime_error("prediction preview CUDA retirement failed");
  auto available = std::ranges::find_if(slots_, [](const auto& slot) {
    return !slot || (slot.use_count() == 1 && slot->state_->unsafe == cudaSuccess);
  });
  if (available == slots_.end())
    return {};
  const VisualExtent extent{pixels.width, pixels.height};
  if ((!pixels.chw && !pixels.rgb8) || (pixels.chw && pixels.rgb8) || !pixels.custody ||
      !extent.valid() ||
      (predictions.size() > contracts::kAnnotationObjectCapacity ||
       ground_truth.size() > contracts::kAnnotationObjectCapacity) ||
      !catalog || classes < 0 ||
      static_cast<std::size_t>(classes) > rfdetr::kMaximumClassOutputSlots)
    throw std::invalid_argument("prediction preview source is invalid");
  const auto count = predictions.size();
  for (const auto& prediction : predictions) {
    const auto category = prediction.class_reference;
    if (category < 0 || category >= classes ||
        prediction.class_domain != annotations.class_domain ||
        (prediction.class_domain ==
             mmltk::backend::data::catalog::ClassReferenceDomain::Foreground &&
         static_cast<std::size_t>(category) >= catalog->size()))
      throw std::invalid_argument("prediction reference disagrees with its declared domain");
    if (category >= 0 && static_cast<std::size_t>(category) < catalog->size() &&
        catalog->names()[category].size() > mmltk::frameworks::reflection::kMaximumNameBytes)
      throw std::invalid_argument("prediction label exceeds the visual name capacity");
  }
  if (count && (annotations.count.value() != count || !annotations.confidences.address ||
                annotations.confidences.capacity_bytes < count * sizeof(float) ||
                (annotations.masks_available && !annotations.masks.address)))
    throw std::invalid_argument("prediction annotations disagree with produced values");
  const auto pixel_count = rfdetr::checked_prediction_extent(extent.width, extent.height,
                                                             rfdetr::kMaximumEncodedMaskPixels);
  const auto pixel_bytes = rfdetr::checked_prediction_extent(pixel_count, 3U * sizeof(float),
                                                             rfdetr::kMaximumPredictionTensorBytes);
  const auto mask_bytes = annotations.masks_available && annotations.masks.address && count
                              ? rfdetr::checked_prediction_extent(
                                    pixel_count, count, rfdetr::kMaximumPredictionTensorBytes)
                              : 0U;
  std::size_t ground_truth_words = 0U;
  for (const auto& gt : ground_truth) {
    if (gt.class_reference < 0 || static_cast<std::size_t>(gt.class_reference) >= catalog->size())
      throw std::invalid_argument("preview ground truth category is invalid");
    if (gt.mask.runs.size() > rfdetr::kMaximumPredictionMaskRuns - ground_truth_words / 2U)
      throw std::invalid_argument("preview ground truth RLE exceeds capacity");
    ground_truth_words += gt.mask.runs.size() * 2U;
  }
  std::vector<std::uint32_t> skeleton_words;
  std::vector<SkeletonSpan> skeletons;
  for (const auto& prediction : predictions)
    append_skeleton(skeleton_words, skeletons, prediction, *catalog, classes, false);
  for (const auto& gt : ground_truth)
    append_skeleton(skeleton_words, skeletons, gt, *catalog, classes, true);
  const auto joint_bytes = annotations.keypoints_available
                               ? rfdetr::checked_prediction_extent(
                                     count,
                                     annotations.keypoint_capacity *
                                         sizeof(mmltk::backend::ml::runtime::AnalysisKeypoint),
                                     rfdetr::kMaximumPredictionTensorBytes)
                               : 0U;
  if (joint_bytes && (!annotations.keypoints.address || !annotations.keypoint_counts.address ||
                      annotations.keypoints.capacity_bytes < joint_bytes ||
                      annotations.keypoint_counts.capacity_bytes < count * sizeof(std::int32_t)))
    throw std::invalid_argument("preview joint planes exceed the produced storage");
  const auto joint_storage_bytes =
      joint_bytes ? joint_bytes + count * sizeof(std::int32_t) + 3U : 0U;
  const auto raw_bytes = joint_storage_bytes + pixel_bytes +
                         count * (5U * sizeof(float) + sizeof(std::int32_t) + 3U) + mask_bytes;
  const auto layout_after_pixels = [&](std::size_t bytes) {
    const auto ground_truth_offset = (bytes + 3U) & ~std::size_t{3U};
    const auto scratch_offset =
        ground_truth_offset + (ground_truth_words + skeleton_words.size()) * sizeof(std::uint32_t);
    return std::array{ground_truth_offset, scratch_offset,
                      scratch_offset + (composition ? pixel_count * 8U : 0U)};
  };
  const auto admitted_bytes = layout_after_pixels(raw_bytes)[2];
  if (admitted_bytes > rfdetr::kMaximumPredictionTensorBytes)
    throw std::invalid_argument("prediction raw preview exceeds storage capacity");
  // Admission above deliberately retains the former float and full aggregate bounds.
  // Every physical extent is bounded by that admitted layout; RGB's aligned prefix
  // cannot exceed 12P, including odd pixel counts.
  const auto physical_pixels = pixels.rgb8 ? pixel_count * 3U : pixel_bytes;
  const auto boxes_offset = (physical_pixels + alignof(float) - 1U) & ~(alignof(float) - 1U);
  const auto physical_raw_bytes = boxes_offset + (raw_bytes - pixel_bytes);
  const auto [ground_truth_offset, scratch_offset, bytes] = layout_after_pixels(physical_raw_bytes);
  if (bytes > admitted_bytes)
    throw std::invalid_argument("prediction compact preview exceeds admitted storage");
  const auto device = pixels.device >= 0 ? pixels.device : execution_.device;
  // Resolve policy before touching a reusable receiver slot. An unavailable
  // source does not invalidate its settled high-water allocation.
  std::optional<gpu::DeviceExecution> source_execution;
  if (!*available || !(*available)->state_->source_context ||
      (*available)->state_->source_context->device() != device)
    source_execution =
        device == execution_.device
            ? execution_
            : gpu::resolve_device_execution(device, mmltk::common::system::NumaTopology::Capture());
  bool slot_mutated = false;
  try {
    if (!*available)
      *available = std::shared_ptr<PredictionPreviewFrame>(new PredictionPreviewFrame(
          context_, retirement_, pixels.custody, operations_.context_api));
    auto& state = *(*available)->state_;
    std::unique_lock state_lock(state.mutex, std::try_to_lock);
    if (!state_lock)
      return {};
    checked(state.unsafe);
    auto scope = (*available)->ContextScope();
    scope.Run([&] {
      if (source_execution)
        state.candidate_source_context.emplace(operations_.source_context(*source_execution));
      slot_mutated = true;
      // A free slot has no CPU readers, but its previous source may still be
      // writing. Keep that source's custody and context through physical settlement.
      if (state.source_context) {
        state.source_context->Bind();
        if (state.source_recorded)
          checked(cudaEventSynchronize(state.source_ready));
        state.source_custody.reset();
        state.decoded_source.reset();
        state.rgb8 = nullptr;
        if (state.source_context->device() != device) {
          if (state.source_ready)
            checked(cudaEventDestroy(state.source_ready));
          state.source_ready = nullptr;
          state.source_recorded = false;
          state.context.Bind();
          state.source_context.reset();
        }
      }
      if (state.candidate_source_context) {
        state.source_context = std::move(state.candidate_source_context);
        state.candidate_source_context.reset();
      }
      state.source_custody = pixels.custody;
      if (!state.source_ready) {
        state.source_context->Bind();
        checked(cudaEventCreateWithFlags(&state.source_ready, cudaEventDisableTiming));
      }
      state.context.Bind();
      state.Reserve(bytes);
      state.pixels = pixels.rgb8 ? PredictionPreviewFrame::State::Pixels::Rgb8
                                 : PredictionPreviewFrame::State::Pixels::ChwFloat;
      state.rgb8 = pixels.rgb8;
      state.decoded_source = pixels.rgb8 ? pixels.custody : std::shared_ptr<void>{};
      state.register_host = operations_.register_host;
      state.upload = operations_.upload;
      state.convert = operations_.convert;
      state.convert_rgb8 = operations_.convert_rgb8;
      state.clear_semantic = operations_.clear_semantic;
      if (state.capture == std::numeric_limits<std::uint64_t>::max())
        throw std::runtime_error("preview capture identity exhausted");
      ++state.capture;
      state.prepared = state.pending = {};
      state.placement = execution_.placement;
      state.extent = extent;
      state.boxes_offset = boxes_offset;
      state.confidences_offset = state.boxes_offset + count * 4U * sizeof(float);
      state.labels_offset = state.confidences_offset + count * sizeof(float);
      state.masks_offset = state.labels_offset + count * sizeof(std::int32_t);
      state.keypoints_offset = (state.masks_offset + mask_bytes + 3U) & ~std::size_t{3U};
      state.keypoint_counts_offset = state.keypoints_offset + joint_bytes;
      state.keypoint_bytes = joint_bytes;
      state.colors_offset = joint_bytes
                                ? state.keypoint_counts_offset + count * sizeof(std::int32_t)
                                : state.masks_offset + mask_bytes;
      state.skeleton_offset = ground_truth_offset + ground_truth_words * sizeof(std::uint32_t);
      state.skeleton_words = std::move(skeleton_words);
      state.skeletons = std::move(skeletons);
      state.masks = mask_bytes != 0U;
      state.ground_truth.assign(ground_truth.begin(), ground_truth.end());
      state.ground_truth_runs.clear();
      state.ground_truth_runs.reserve(ground_truth_words);
      for (const auto& gt : ground_truth)
        for (const auto& [start, length] : gt.mask.runs) {
          state.ground_truth_runs.push_back(start);
          state.ground_truth_runs.push_back(length);
        }
      std::vector<int> ground_truth_labels;
      ground_truth_labels.reserve(ground_truth.size());
      for (const auto& gt : ground_truth)
        ground_truth_labels.push_back(gt.class_reference);
      state.ground_truth_colors = raster::category_colors(ground_truth_labels, classes);
      state.ground_truth_offset = ground_truth_offset;
      state.scratch_offset = scratch_offset;
      state.composition = composition;
      state.catalog = std::move(catalog);
      state.category_count = classes;
      state.predictions.clear();
      state.predictions.reserve(count);
      for (const auto& prediction : predictions)
        state.predictions.push_back(prediction);
      auto* destination = static_cast<std::uint8_t*>(state.storage.active());
      const auto source_stream = reinterpret_cast<cudaStream_t>(pixels.stream);
      bool source_submitted = false;
      try {
        const auto receiver_context = scope.Current();
        auto source_scope = (*available)->ContextScope();
        source_scope.Run([&] {
          state.source_context->Bind();
          const auto source_context = source_scope.Current();
          // A sole CPU reference does not prove the preceding peer write
          // complete. Order reuse on this source stream before re-recording
          // the event, including same-capacity never-drawn captures.
          if (state.source_recorded) {
            source_submitted = true;
            checked(operations_.wait(source_stream, state.source_ready, 0U));
          }
          // Custody reads share the source stream. Reuse is ordered even if a later
          // copy or event record fails; no receiver-stream wait can be lost.
          const auto copy = [&](void* target, const void* source, std::size_t size) {
            source_submitted = true;
            if (operations_.copy(reinterpret_cast<CUdeviceptr>(target), receiver_context,
                                 reinterpret_cast<CUdeviceptr>(source), source_context, size,
                                 reinterpret_cast<CUstream>(pixels.stream)) != CUDA_SUCCESS)
              throw std::runtime_error("prediction raw custody copy failed");
          };
          if (pixels.chw)
            copy(destination, pixels.chw, pixel_bytes);
          if (count) {
            copy(destination + state.boxes_offset,
                 reinterpret_cast<const void*>(annotations.boxes_xyxy.address),
                 count * 4U * sizeof(float));
            copy(destination + state.confidences_offset,
                 reinterpret_cast<const void*>(annotations.confidences.address),
                 count * sizeof(float));
            copy(destination + state.labels_offset,
                 reinterpret_cast<const void*>(annotations.class_references.address),
                 count * sizeof(std::int32_t));
            if (mask_bytes)
              copy(destination + state.masks_offset,
                   reinterpret_cast<const void*>(annotations.masks.address), mask_bytes);
            if (joint_bytes) {
              copy(destination + state.keypoints_offset,
                   reinterpret_cast<const void*>(annotations.keypoints.address), joint_bytes);
              copy(destination + state.keypoint_counts_offset,
                   reinterpret_cast<const void*>(annotations.keypoint_counts.address),
                   count * sizeof(std::int32_t));
            }
          }
          checked(operations_.record(state.source_ready, source_stream));
          state.source_recorded = true;
        });
      } catch (...) {
        const auto failure = std::current_exception();
        try {
          std::rethrow_exception(failure);
        } catch (const gpu::CudaContextFailure& error) {
          if (error.terminal())
            throw;
        } catch (...) {
        }
        cudaError_t source_status = cudaSuccess;
        if (source_submitted) {
          try {
            auto source_scope = (*available)->ContextScope();
            source_scope.Run([&] {
              state.source_context->Bind();
              source_status = operations_.settle(source_stream);
            });
          } catch (...) {
            source_status = cudaErrorUnknown;
          }
        }
        if (source_status != cudaSuccess) {
          unsafe_source_ = true;
          state.source_custody = std::move(pixels.custody);
          (*available)->RetainUnsafe(source_status);
          throw gpu::CudaContextFailure(true);
        }
        std::rethrow_exception(failure);
      }
    });
    return *available;
  } catch (...) {
    const auto failure = std::current_exception();
    // Destruction itself can discover an unproved source/restore outcome.
    // Inspect authority only after that exact owner has settled or retained.
    if (slot_mutated || !retirement_->admission_open())
      available->reset();
    if (!retirement_->admission_open()) {
      unsafe_source_ = true;
      if (pixels.stop_source) {
        try {
          pixels.stop_source(pixels.source_control);
        } catch (...) {
        }
      }
      throw mmltk::backend::ml::runtime::CudaOperationError{cudaErrorUnknown,
                                                            "prediction caller context custody"};
    }
    std::rethrow_exception(failure);
  }
}

int PredictionPreviewFrame::receiver_device() const noexcept {
  return state_->context.device();
}

bool PredictionPreviewFrame::CompatibleWith(const gpu::SystemImageRuntime& runtime) const noexcept {
  return runtime.UsesContext(state_->context);
}

void PredictionPreviewFrame::Draw(gpu::SystemImageRuntime& runtime,
                                  gpu::SystemImageRuntime::OutputCandidate& candidate) const {
  const std::array regions{PredictionPreviewComposition::Region{
    shared_from_this(), {0U, 0U, state_->extent.width, state_->extent.height}}};
  PredictionPreviewComposition::Draw(runtime, candidate, state_->extent, regions, {});
}

void PredictionPreviewComposition::Draw(gpu::SystemImageRuntime& runtime,
                                        gpu::SystemImageRuntime::OutputCandidate& candidate,
                                        VisualExtent extent, std::span<const Region> regions,
                                        Options options, PredictionPreviewComposition* retained,
                                        gpu::ImageProductBuffer::ProductSubmit finalize) {
  if (!extent.valid() || regions.size() > kMaximumFrames)
    throw std::invalid_argument("preview composition extent or count is invalid");
  if (retained && regions.size() > 6U)
    throw std::invalid_argument("retained preview exceeds six regions");
  std::shared_ptr<gpu::TerminalCudaRetirementOwner> retirement;
  for (const auto& region : regions) {
    if (!region.frame || !region.crop.width || !region.crop.height ||
        region.crop.x > extent.width || region.crop.width > extent.width - region.crop.x ||
        region.crop.y > extent.height || region.crop.height > extent.height - region.crop.y)
      throw std::invalid_argument("preview composition region is invalid");
    if (!region.frame->CompatibleWith(runtime))
      throw std::runtime_error("Preview belongs to a retired visual context");
    if (retirement && retirement != region.frame->retirement_)
      throw std::invalid_argument("preview composition spans resource owners");
    retirement = region.frame->retirement_;
  }
  // Reserve before reads, and allocate/capture the complete real aggregate before
  // publishing. Installation after failure cannot allocate or lose an earlier tile.
  gpu::TerminalCudaRetirementLease lease;
  if (retirement)
    lease = gpu::ReserveTerminalCudaLease(*retirement);

  /// Retains the complete drawing set until outer publication settles.
  struct Submission final {
    /// Defines the destination image size in pixels.
    VisualExtent extent;
    /// Freezes overlay choices for the submitted draw.
    Options options;
    /// Keeps every source frame and destination rectangle alive together.
    std::vector<Region> regions;
    /// Retains destination resources when submission cannot be safely retired.
    gpu::SystemImageRuntime::UnsafeCustody output;
  };

  auto submission = std::make_shared<Submission>(
      extent, options, std::vector<Region>(regions.begin(), regions.end()),
      gpu::SystemImageRuntime::UnsafeCustody{});
  Allocation* allocation = nullptr;
  Allocation staged;
  const auto prior_allocations = candidate.allocations();
  try {
    runtime.PublishRetained(
        candidate, extent.width, extent.height,
        [submission, &runtime, retained, &allocation, &staged, prior_allocations, &finalize](
            auto clean, auto semantic, auto stream) {
          const auto clear = [&](auto plane) {
            checked(cudaMemset2DAsync(reinterpret_cast<void*>(plane.data),
                                      plane.descriptor.pitch_bytes, 0, plane.descriptor.row_bytes(),
                                      plane.descriptor.height,
                                      reinterpret_cast<cudaStream_t>(stream)));
          };
          bool initialize = true;
          if (retained) {
            auto found = std::ranges::find_if(retained->allocations_, [&](const auto& value) {
              return (value.clean == clean.allocation && value.semantic == semantic.allocation) ||
                     (prior_allocations[0].identity != 0U && value.clean == prior_allocations[0] &&
                      value.semantic == prior_allocations[1]);
            });
            allocation =
                found == retained->allocations_.end()
                    ? &retained
                           ->allocations_[retained->replacement_++ % retained->allocations_.size()]
                    : &*found;
            initialize = !allocation->initialized || allocation->clean != clean.allocation ||
                         allocation->semantic != semantic.allocation ||
                         allocation->extent != submission->extent ||
                         allocation->padding != submission->options.atlas_padding;
            // A removed or moved region exposes padding and changes the layout.
            for (std::size_t index = 0U; !initialize && index < allocation->count; ++index)
              initialize = std::ranges::none_of(submission->regions, [&](const auto& region) {
                return region.crop == allocation->cells[index].crop;
              });
            if (initialize)
              *allocation = {};
            staged = *allocation;
            staged.clean = clean.allocation;
            staged.semantic = semantic.allocation;
            staged.extent = submission->extent;
            staged.padding = submission->options.atlas_padding;
            staged.initialized = true;
            staged.count = submission->regions.size();
          }
          if (initialize &&
              (submission->regions.size() != 1U ||
               submission->regions.front().crop !=
                   VisualRegion{0U, 0U, submission->extent.width, submission->extent.height})) {
            if (submission->options.atlas_padding) {
              constexpr auto color = raster::kAtlasPadding;
              constexpr unsigned packed = unsigned(color.r) | (unsigned(color.g) << 8U) |
                                          (unsigned(color.b) << 16U) | (unsigned(color.a) << 24U);
              const auto status = cuMemsetD2D32Async(
                  clean.data, clean.descriptor.pitch_bytes, packed, clean.descriptor.width,
                  clean.descriptor.height, reinterpret_cast<CUstream>(stream));
              if (status != CUDA_SUCCESS)
                throw std::runtime_error("validation atlas padding failed: " +
                                         std::to_string(status));
            } else
              clear(clean);
            clear(semantic);
          }
          const auto plane_region = [](gpu::ImagePlaneView plane, VisualRegion crop) {
            plane.data += static_cast<std::size_t>(crop.y) * plane.descriptor.pitch_bytes +
                          static_cast<std::size_t>(crop.x) * 4U;
            plane.descriptor.width = crop.width;
            plane.descriptor.height = crop.height;
            return plane;
          };
          const auto& overlays = submission->options;
          for (std::size_t index = 0U; index < submission->regions.size(); ++index) {
            const auto& region = submission->regions[index];
            bool write_clean = true, write_semantic = true;
            if (allocation && !initialize) {
              for (std::size_t previous = 0U; previous < allocation->count; ++previous) {
                auto& cell = allocation->cells[previous];
                if (cell.crop != region.crop)
                  continue;
                const bool same = cell.frame.lock() == region.frame &&
                                  cell.capture == region.frame->state_->capture;
                write_clean = !same || !cell.clean;
                write_semantic = !same || !cell.semantic || cell.options != overlays;
                // Invalidate the real destination before its first possible write.
                if (write_clean)
                  cell.clean = false;
                if (write_semantic)
                  cell.semantic = false;
                break;
              }
            }
            if (write_clean || write_semantic)
              region.frame->DrawRegion(
                  runtime, plane_region(clean, region.crop), plane_region(semantic, region.crop),
                  stream, overlays.prediction_boxes, overlays.prediction_masks,
                  overlays.ground_truth_boxes, overlays.ground_truth_masks,
                  overlays.complementary_layers, write_clean, write_semantic,
                  overlays.confidence_threshold, overlays.prediction_keypoints,
                  overlays.ground_truth_keypoints, overlays.prediction_uncertainty,
                  overlays.ground_truth_uncertainty);
            if (allocation)
              staged.cells[index] = {
                region.frame, region.frame->state_->capture, region.crop, overlays, true, true};
          }
          if (finalize)
            finalize(clean, semantic, stream);
        });
    if (allocation)
      *allocation = std::move(staged);
    // PublishRetained's completion, including its outer stream settlement,
    // proves every source read and staging upload complete before release.
    for (const auto& region : submission->regions) {
      const auto& frame = *region.frame;
      std::lock_guard lock(frame.state_->mutex);
      auto scope = frame.CompositionScope();
      scope.Run([&] {
        frame.state_->prepared = frame.state_->pending;
        frame.state_->rgb8 = nullptr;
        frame.state_->source_context->Bind();
        frame.state_->decoded_source.reset();
        frame.state_->source_custody.reset();
        frame.state_->source_recorded = false;
      });
    }
  } catch (...) {
    const auto failure = std::current_exception();
    // Failed submission may have partially overwritten scratch or upload storage.
    // Only previously settled, untouched preparation survives an ordinary failure.
    for (const auto& region : submission->regions) {
      region.frame->state_->pending = region.frame->state_->prepared;
    }
    const bool unsafe_frame = std::ranges::any_of(submission->regions, [](const auto& region) {
      return region.frame->state_->unsafe.load() != cudaSuccess;
    });
    if (gpu::is_image_execution_failure(failure) || unsafe_frame ||
        (retirement && !retirement->admission_open())) {
      submission->output = runtime.Retire(failure).custody;
      if (retirement) {
        // These are the actual shared frame owners, retaining raw storage,
        // pinned staging, scratch, source contexts and decoded sources.
        // Install closes pool admission before the transaction can release.
        for (const auto& region : submission->regions)
          region.frame->state_->unsafe.store(cudaErrorUnknown);
        std::move(lease).Install(gpu::TerminalCudaCustody::Share(std::move(submission)),
                                 cudaErrorUnknown);
      }
      if (!gpu::is_image_execution_failure(failure))
        throw gpu::ImageStreamExecutionFailure(failure);
    }
    std::rethrow_exception(failure);
  }
}

void PredictionPreviewFrame::DrawRegion(
    gpu::SystemImageRuntime& runtime, gpu::ImagePlaneView clean, gpu::ImagePlaneView semantic,
    std::uintptr_t stream, bool prediction_boxes, bool prediction_masks, bool ground_truth_boxes,
    bool ground_truth_masks, bool complementary_layers, bool write_clean, bool write_semantic,
    std::optional<float> confidence_threshold, bool prediction_keypoints,
    bool ground_truth_keypoints, bool prediction_uncertainty, bool ground_truth_uncertainty) const {
  if (!CompatibleWith(runtime))
    throw std::runtime_error("Preview belongs to a retired visual context");
  auto& state = *state_;
  std::lock_guard state_lock(state.mutex);
  checked(state.unsafe);
  {
    auto scope = CompositionScope();
    scope.Run([&] {
      state.context.Bind();
      const auto cuda_stream = reinterpret_cast<cudaStream_t>(stream);
      checked(cudaStreamWaitEvent(cuda_stream, state.source_ready, 0U));
      auto* data = static_cast<std::uint8_t*>(state.storage.active());
      state.pending = state.prepared;
      const bool upload_gt = write_semantic && ground_truth_masks && !state.prepared.ground_truth &&
                             !state.ground_truth_runs.empty();
      const bool upload_skeletons =
          write_semantic && !state.prepared.skeletons && !state.skeleton_words.empty();
      if ((state.rgb8 || upload_gt || upload_skeletons) && !state.pinned)
        state.pinned = std::make_unique<gpu::PinnedHostBuffer>(scope.Current(), state.placement,
                                                               false, state.register_host);
      const auto rgb_bytes =
          state.rgb8 ? static_cast<std::size_t>(state.extent.width) * state.extent.height * 3U : 0U;
      const auto gt_bytes = upload_gt ? state.ground_truth_runs.size() * sizeof(std::uint32_t) : 0U;
      const auto skeleton_bytes =
          upload_skeletons ? state.skeleton_words.size() * sizeof(std::uint32_t) : 0U;
      if (rgb_bytes + gt_bytes + skeleton_bytes != 0U)
        state.pinned->ensure_bytes(rgb_bytes + gt_bytes + skeleton_bytes);
      if (state.rgb8) {
        const auto bytes = rgb_bytes;
        std::memcpy(state.pinned->data(), state.rgb8, bytes);
        checked(
            state.upload(data, state.pinned->data(), bytes, cudaMemcpyHostToDevice, cuda_stream));
      }
      const bool scale = clean.descriptor.width != state.extent.width ||
                         clean.descriptor.height != state.extent.height;
      if (scale && !state.composition)
        throw std::invalid_argument("preview composition storage was not admitted");
      // Composition retains one native clean/semantic preparation for output,
      // atlas and detail alike; changing destination geometry only resamples it.
      const bool prepared_storage = state.composition;
      const auto pitch = static_cast<std::size_t>(state.extent.width) * 4U;
      auto* clean_pixels = prepared_storage ? data + state.scratch_offset
                                            : reinterpret_cast<std::uint8_t*>(clean.data);
      auto* semantic_pixels = prepared_storage
                                  ? data + state.scratch_offset + pitch * state.extent.height
                                  : reinterpret_cast<std::uint8_t*>(semantic.data);
      const auto clean_pitch = prepared_storage ? pitch : clean.descriptor.pitch_bytes;
      const auto semantic_pitch = prepared_storage ? pitch : semantic.descriptor.pitch_bytes;
      raster::MutableBytes overlay{semantic_pixels, semantic_pitch,
                                   static_cast<int>(state.extent.width),
                                   static_cast<int>(state.extent.height)};
      if (write_clean && (!prepared_storage || !state.prepared.clean)) {
        if (prepared_storage)
          state.prepared.clean = false;
        const auto converted =
            state.pixels == State::Pixels::Rgb8
                ? state.convert_rgb8(data, state.extent.width, state.extent.height, clean_pixels,
                                     clean_pitch, cuda_stream)
                : state.convert(reinterpret_cast<const float*>(data), state.extent.width,
                                state.extent.height, clean_pixels, clean_pitch, cuda_stream);
        checked(static_cast<cudaError_t>(converted));
        if (prepared_storage)
          state.pending.clean = true;
      }
      const PredictionPreviewComposition::Options semantic_options{
        prediction_boxes,       prediction_masks,        ground_truth_boxes,
        ground_truth_masks,     complementary_layers,    false,
        confidence_threshold,   prediction_keypoints,    ground_truth_keypoints,
        prediction_uncertainty, ground_truth_uncertainty};
      if (write_semantic && (!prepared_storage || !state.prepared.semantic ||
                             state.prepared.options != semantic_options)) {
        if (prepared_storage)
          state.prepared.semantic = false;
        checked(state.clear_semantic(semantic_pixels, semantic_pitch, 0, pitch, state.extent.height,
                                     cuda_stream));
        const auto draw_prediction = [&] {
          if (!state.predictions.empty() && (prediction_boxes || prediction_masks)) {
            if (!state.prepared.colors) {
              checked(static_cast<cudaError_t>(raster::build_category_colors_cuda(
                  {reinterpret_cast<const int*>(data + state.labels_offset),
                   state.predictions.size(),
                   state.category_count,
                   data + state.colors_offset,
                   {reinterpret_cast<void*>(stream)}})));
              state.pending.colors = true;
            }
            checked(static_cast<cudaError_t>(raster::raster_instance_overlay_rgba(
                {.overlay = overlay,
                 .instances = {reinterpret_cast<const float*>(data + state.boxes_offset),
                               data + state.colors_offset,
                               reinterpret_cast<const int*>(data + state.labels_offset),
                               static_cast<int>(state.predictions.size())},
                 .masks = prediction_masks && state.masks
                              ? reinterpret_cast<const bool*>(data + state.masks_offset)
                              : nullptr,
                 .mask_alpha = 96U,
                 .box_thickness = prediction_boxes ? 2 : 0,
                 .stream = {reinterpret_cast<void*>(stream)},
                 .labels = !state.composition,
                 .blend = complementary_layers && !state.ground_truth.empty() &&
                                  (ground_truth_boxes || ground_truth_masks)
                              ? raster::OverlayBlend::AddRgb
                              : raster::OverlayBlend::Replace,
                 .confidences = confidence_threshold ? reinterpret_cast<const float*>(
                                                           data + state.confidences_offset)
                                                     : nullptr,
                 .confidence_threshold = confidence_threshold.value_or(0.0F)})));
          }
        };
        if (!complementary_layers)
          draw_prediction();
        if (upload_gt) {
          const auto bytes = state.ground_truth_runs.size() * sizeof(std::uint32_t);
          auto* staging = static_cast<std::uint8_t*>(state.pinned->data()) + rgb_bytes;
          std::memcpy(staging, state.ground_truth_runs.data(), bytes);
          checked(state.upload(data + state.ground_truth_offset, staging, bytes,
                               cudaMemcpyHostToDevice, cuda_stream));
          state.pending.ground_truth = true;
        }
        if (upload_skeletons) {
          auto* staging = static_cast<std::uint8_t*>(state.pinned->data()) + rgb_bytes + gt_bytes;
          std::memcpy(staging, state.skeleton_words.data(), skeleton_bytes);
          checked(state.upload(data + state.skeleton_offset, staging, skeleton_bytes,
                               cudaMemcpyHostToDevice, cuda_stream));
          state.pending.skeletons = true;
        }
        for (const auto& skeleton : state.skeletons) {
          const bool uncertainty =
              skeleton.ground_truth ? ground_truth_uncertainty : prediction_uncertainty;
          if (skeleton.ground_truth ? !ground_truth_keypoints && !uncertainty
                                    : (!prediction_keypoints && !uncertainty) ||
                                          skeleton.score < confidence_threshold.value_or(0.0F))
            continue;
          checked(static_cast<cudaError_t>(raster::raster_projected_skeleton(
              overlay, reinterpret_cast<const std::uint32_t*>(data + state.skeleton_offset),
              skeleton, {reinterpret_cast<void*>(stream)},
              skeleton.ground_truth ? ground_truth_keypoints : prediction_keypoints, uncertainty,
              skeleton.ground_truth && complementary_layers)));
        }
        std::size_t word = 0U, gt_index = 0U;
        for (const auto& gt : state.ground_truth) {
          raster::RgbColor color{state.ground_truth_colors[gt_index * 3U],
                                 state.ground_truth_colors[gt_index * 3U + 1U],
                                 state.ground_truth_colors[gt_index * 3U + 2U]};
          if (complementary_layers) {
            color.r = 255U - color.r;
            color.g = 255U - color.g;
            color.b = 255U - color.b;
          }
          ++gt_index;
          if (ground_truth_masks && !gt.mask.runs.empty())
            checked(static_cast<cudaError_t>(raster::raster_mask_runs_rgba(
                {.overlay = overlay,
                 .run_pairs =
                     reinterpret_cast<const std::uint32_t*>(data + state.ground_truth_offset) +
                     word,
                 .run_count = static_cast<std::uint32_t>(gt.mask.runs.size()),
                 .color = {color.r, color.g, color.b, 96U},
                 .stream = {reinterpret_cast<void*>(stream)}})));
          if (ground_truth_boxes) {
            const raster::IntRect box{static_cast<int>(std::floor(gt.bbox_xyxy[0])),
                                      static_cast<int>(std::floor(gt.bbox_xyxy[1])),
                                      static_cast<int>(std::ceil(gt.bbox_xyxy[2])),
                                      static_cast<int>(std::ceil(gt.bbox_xyxy[3]))};
            checked(static_cast<cudaError_t>(raster::raster_box_outline_rgba(
                {.overlay = overlay,
                 .box = box,
                 .color = {color.r, color.g, color.b},
                 .thickness = 1,
                 .stream = {reinterpret_cast<void*>(stream)},
                 .clip = {static_cast<int>(std::max<std::int64_t>(0, std::int64_t{box.x1} - 1)),
                          static_cast<int>(std::max<std::int64_t>(0, std::int64_t{box.y1} - 1)),
                          static_cast<int>(
                              std::min<std::int64_t>(overlay.width, std::int64_t{box.x2} + 1)),
                          static_cast<int>(std::min<std::int64_t>(overlay.height,
                                                                  std::int64_t{box.y2} + 1))}})));
          }
          word += gt.mask.runs.size() * 2U;
        }
        if (complementary_layers)
          draw_prediction();
        if (prepared_storage) {
          state.pending.semantic = true;
          state.pending.options = semantic_options;
        }
      }
      if (prepared_storage) {
        if (write_clean)
          checked(static_cast<cudaError_t>(raster::scale_rgba(
              {clean_pixels, clean_pitch, overlay.width, overlay.height},
              {reinterpret_cast<std::uint8_t*>(clean.data), clean.descriptor.pitch_bytes,
               static_cast<int>(clean.descriptor.width), static_cast<int>(clean.descriptor.height)},
              stream)));
        if (write_semantic)
          checked(static_cast<cudaError_t>(raster::scale_rgba(
              {semantic_pixels, semantic_pitch, overlay.width, overlay.height},
              {reinterpret_cast<std::uint8_t*>(semantic.data), semantic.descriptor.pitch_bytes,
               static_cast<int>(semantic.descriptor.width),
               static_cast<int>(semantic.descriptor.height)},
              stream)));
      }
    });
    // The enclosing PublishRetained owns completion and partial-write settlement.
    // Keep staging and decoded custody alive until that actual boundary.
  }
}
}  // namespace mmltk::controller::detail
