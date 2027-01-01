#include "live_manual_overlay_worker.h"
#include "backend/imaging/annotation/manual_mask_mapping.h"
#include "drawing/detail/overlay_palette.h"
#include <cuda.h>
#include <cuda_runtime_api.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <span>
#include <stdexcept>
#include <utility>
import mmltk.backend.imaging.raster;

namespace mmltk::backend::media::live {
/// Use annotation mapping to project deferred source masks into the overlay.
namespace annotation = mmltk::backend::imaging::annotation;
/// Submit native mask and geometry primitives through the imaging raster API.
namespace raster = mmltk::backend::imaging::raster;

namespace {
/// Size the brush upload in bytes for all integer coordinate pairs.
constexpr auto kBrushBytes = kManualOverlayBrushValueCount * sizeof(int);
/// Sweep one full turn in radians when generating the brush outline.
constexpr double kTwoPi = 6.28318530717958647692;

/// Require strictly increasing corners on both axes before drawing an outline.
[[nodiscard]] bool box_has_area(const ManualOverlayBox& box) noexcept {
  return box.x2 > box.x1 && box.y2 > box.y1;
}

/// Borrow a valid indexed instance from the base list followed by interaction additions.
[[nodiscard]] const ManualOverlayInstance& instance_at(
    const ManualOverlayDocumentSnapshot& snapshot, const std::size_t index) {
  return index < snapshot.instances.size()
             ? snapshot.instances[index]
             : snapshot.interaction_instances[index - snapshot.instances.size()];
}

/// Add a count only when the destination exists and the sum fits its limit without overflow.
[[nodiscard]] bool add_bounded(const std::size_t count, const std::size_t limit,
                               std::size_t* total) noexcept {
  if (total == nullptr || *total > limit || count > limit - *total)
    return false;
  *total += count;
  return true;
}

/// Compute the first RGBA byte of a validated region using the target's byte pitch.
[[nodiscard]] std::uint8_t* offset_rgba(const CUdeviceptr rgba, const std::size_t pitch,
                                        const ManualOverlayMaskRegion region) noexcept {
  return reinterpret_cast<std::uint8_t*>(rgba) +
         static_cast<std::size_t>(region.capture_y) * pitch +
         static_cast<std::size_t>(region.capture_x) * 4U;
}
}  // namespace

LiveManualOverlayWorker::LiveManualOverlayWorker(
    ManualOverlayDocument& document, const std::uint32_t count, const std::uint32_t width,
    const std::uint32_t height, const std::uint32_t maximum_instances,
    const LiveManualOverlayUploadLimits upload_limits, LivePhysicalCudaContext cuda)
    : document_(document),
      cuda_(std::move(cuda)),
      slots_(count == 0U ? nullptr : std::make_shared_for_overwrite<Slot[]>(count)),
      slot_count_(count),
      width_(width),
      height_(height),
      maximum_instances_(maximum_instances),
      upload_limits_(upload_limits) {
  if (count == 0U || width == 0U || height == 0U || maximum_instances == 0U ||
      !upload_limits.valid() || !cuda_.valid())
    throw std::invalid_argument("Live manual overlay requires fixed CUDA storage");
  try {
    auto scope = cuda_.scope();
    if (!scope)
      throw std::runtime_error("enter Live manual-overlay CUDA scope");
    for (std::uint32_t index = 0U; index < count; ++index) {
      Slot& slot = slots_[index];
      slot.index = index;
      slot.completed = ready_;
      slot.packed = std::make_unique<PackedInstance[]>(maximum_instances);
      slot.target.Create(scope, "create Live manual-overlay stream",
                         "create Live manual-overlay event");
      if (!slot.target.Allocate(scope, width, height))
        throw std::runtime_error("allocate Live manual-overlay slot");
    }
  } catch (...) {
    destroy();
    throw;
  }
}

LiveManualOverlayWorker::~LiveManualOverlayWorker() {
  destroy();
}

void LiveManualOverlayWorker::start() noexcept {
  running_.store(true, std::memory_order_release);
}

void LiveManualOverlayWorker::close_admission() noexcept {
  running_.store(false, std::memory_order_release);
}

void LiveManualOverlayWorker::ScrubProduct(Slot& slot) noexcept {
  slot.generation = 0U;
  slot.has_content = false;
}

void LiveManualOverlayWorker::publish_slot(Slot& slot, const SlotState published) noexcept {
  // CLEANUP-IGNORE: Publication already uses the shared slot helper; the adjacent stop functions settle different product resources.
  if (published_.slot == static_cast<int>(slot.index))
    published_.slot = -1;
  publish_live_owner_slot(slot.state, published, [&slot] noexcept { ScrubProduct(slot); });
}

void LiveManualOverlayWorker::stop() noexcept {
  // CLEANUP-OFF: Each owner closes admission and acquires its CUDA scope before its distinct physical settlement; slot primitives are already shared.
  close_admission();
  if (slots_ == nullptr)
    return;
  auto scope = cuda_.scope();
  // CLEANUP-ON
  settle_slots(scope);
}

void LiveManualOverlayWorker::settle_slots(LiveCudaCommandScope& scope) noexcept {
  published_ = {};
  consumed_generation_ = 0;
  retire_live_slots(
      scope, slots_.get(), slot_count_,
      [this](Slot& slot, const SlotState published) noexcept { publish_slot(slot, published); });
}

LiveManualOverlayWorker::SlotReservation LiveManualOverlayWorker::reserve() noexcept {
  return {reserve_live_slot(slots_.get(), slot_count_).slot};
}

bool LiveManualOverlayWorker::ensure_upload(LiveDrawingStorage& storage, const std::size_t bytes,
                                            LiveCudaCommandScope& scope) {
  if (bytes == 0U)
    return true;
  if (!scope.TryPrepareSettledPinned(storage.Pinned(), bytes))
    return false;
  const auto result = storage.PrepareDevice(bytes);
  if (result.allocation_failed() && result.failure == cudaErrorMemoryAllocation)
    return false;
  return scope.Record(result.failure) == cudaSuccess;
}

LiveManualOverlayWorker::PrepareResult LiveManualOverlayWorker::prepare_uploads(
    const ManualOverlayDocumentSnapshot& snapshot, Slot& slot, std::size_t* instance_count_out) {
  if (instance_count_out == nullptr ||
      snapshot.interaction_instances.size() >
          std::numeric_limits<std::size_t>::max() - snapshot.instances.size())
    return PrepareResult::Refused;
  const std::size_t instance_count =
      snapshot.instances.size() + snapshot.interaction_instances.size();
  if (instance_count > maximum_instances_)
    return PrepareResult::Refused;
  *instance_count_out = instance_count;
  std::size_t mask_bytes_total = 0U;
  std::size_t run_values_total = 0U;
  std::size_t point_values_total = 0U;
  std::size_t edge_values_total = 0U;
  const bool dimensions_valid = snapshot.capture_width != 0U && snapshot.capture_height != 0U &&
                                snapshot.capture_width <= width_ &&
                                snapshot.capture_height <= height_;
  if (!dimensions_valid)
    return PrepareResult::Refused;
  for (std::size_t index = 0U; index < instance_count; ++index) {
    const ManualOverlayInstance& instance = instance_at(snapshot, index);
    PackedInstance& packed = slot.packed[index];
    packed = {};
    packed.mask_offset = mask_bytes_total;
    packed.run_value_offset = run_values_total;
    packed.polyline_value_offset = point_values_total;
    packed.point_value_offset = point_values_total;
    packed.edge_value_offset = edge_values_total;
    if (!instance.enabled)
      continue;
    if ((!instance.mask.empty() &&
         (!instance.mask_runs.empty() || instance.deferred_mask_mapping.has_value())) ||
        instance.mask_runs.size() > upload_limits_.run_values / 2U)
      return PrepareResult::Refused;
    if (instance.deferred_mask_mapping.has_value()) {
      packed.deferred_mask_projection = validate_manual_overlay_deferred_mask(
          *instance.deferred_mask_mapping, instance.mask_region, instance.mask_runs,
          snapshot.capture_width, snapshot.capture_height);
      if (!packed.deferred_mask_projection.has_value())
        return PrepareResult::Refused;
    }
    const std::size_t mask_bytes =
        static_cast<std::size_t>(instance.mask_region.width) * instance.mask_region.height;
    const bool has_mask_payload = !instance.mask.empty() || !instance.mask_runs.empty();
    if (has_mask_payload &&
        !manual_overlay_mask_region_contained(instance.mask_region, snapshot.capture_width,
                                              snapshot.capture_height))
      return PrepareResult::Refused;
    if (!instance.mask.empty()) {
      if (mask_bytes == 0U || instance.mask.size() != mask_bytes ||
          !add_bounded(mask_bytes, upload_limits_.mask_bytes, &mask_bytes_total))
        return PrepareResult::Refused;
    } else if (!instance.mask_runs.empty()) {
      if (!packed.deferred_mask_projection.has_value()) {
        const ManualOverlayDeferredMaskMapping local{instance.mask_region.width,
                                                     instance.mask_region.height,
                                                     0U,
                                                     0U,
                                                     instance.mask_region.width,
                                                     instance.mask_region.height,
                                                     snapshot.capture_width,
                                                     snapshot.capture_height,
                                                     0U,
                                                     0U};
        if (!validate_manual_overlay_deferred_mask(local, instance.mask_region, instance.mask_runs,
                                                   snapshot.capture_width, snapshot.capture_height)
                 .has_value())
          return PrepareResult::Refused;
      }
      const std::size_t values = packed.deferred_mask_projection.has_value()
                                     ? packed.deferred_mask_projection->run_value_count
                                     : instance.mask_runs.size() * 2U;
      if (!add_bounded(values, upload_limits_.run_values, &run_values_total))
        return PrepareResult::Refused;
    }
    if (snapshot.renderer_mode != SemanticRenderer::Iced) {
      if (instance.polyline_points.size() >
              static_cast<std::size_t>(std::numeric_limits<int>::max()) ||
          instance.points.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()) ||
          instance.skeleton_edges.size() >
              static_cast<std::size_t>(std::numeric_limits<int>::max()))
        return PrepareResult::Refused;
      packed.polyline_value_offset = point_values_total;
      if (instance.polyline_points.size() > std::numeric_limits<std::size_t>::max() / 2U ||
          !add_bounded(instance.polyline_points.size() * 2U, upload_limits_.point_values,
                       &point_values_total))
        return PrepareResult::Refused;
      packed.point_value_offset = point_values_total;
      if (instance.points.size() > std::numeric_limits<std::size_t>::max() / 2U ||
          !add_bounded(instance.points.size() * 2U, upload_limits_.point_values,
                       &point_values_total))
        return PrepareResult::Refused;
      packed.edge_value_offset = edge_values_total;
      if (instance.skeleton_edges.size() > std::numeric_limits<std::size_t>::max() / 2U ||
          !add_bounded(instance.skeleton_edges.size() * 2U, upload_limits_.edge_values,
                       &edge_values_total))
        return PrepareResult::Refused;
      for (const ManualOverlayEdge edge : instance.skeleton_edges)
        if (edge.source_index >= instance.points.size() ||
            edge.target_index >= instance.points.size())
          return PrepareResult::Refused;
    }
  }
  if (snapshot.selected_instance.has_value() &&
      *snapshot.selected_instance >= snapshot.instances.size())
    return PrepareResult::Refused;
  auto scope = cuda_.scope();
  if (!scope)
    return PrepareResult::CudaFailure;

  /// Pair one validated payload size with the slot storage receiving its upload.
  struct Payload {
    /// Borrow the settled staging and device buffers for this payload.
    LiveDrawingStorage& storage;
    /// Measure the requested capacity after converting bounded scalar counts to bytes.
    std::size_t bytes;
  };

  // Counts were bounded in element units by the validated upload limits.
  const Payload payloads[]{{slot.masks, mask_bytes_total},
                           {slot.runs, run_values_total * sizeof(std::uint32_t)},
                           {slot.points, point_values_total * sizeof(int)},
                           {slot.edges, edge_values_total * sizeof(std::uint32_t)}};
  for (const auto& payload : payloads)
    if (!ensure_upload(payload.storage, payload.bytes, scope))
      return scope ? PrepareResult::Refused : PrepareResult::CudaFailure;
  if (snapshot.renderer_mode != SemanticRenderer::Iced && snapshot.brush_preview &&
      !ensure_upload(slot.brush, kBrushBytes, scope))
    return scope ? PrepareResult::Refused : PrepareResult::CudaFailure;
  auto* masks = slot.masks.Host<std::uint8_t>();
  auto* runs = slot.runs.Host<std::uint32_t>();
  auto* points = slot.points.Host<int>();
  auto* edges = slot.edges.Host<std::uint32_t>();
  for (std::size_t index = 0U; index < instance_count; ++index) {
    // CLEANUP-IGNORE: This enabled-instance prefix belongs to separate packing and rendering passes with different storage and failure behavior.
    const ManualOverlayInstance& instance = instance_at(snapshot, index);
    const PackedInstance& packed = slot.packed[index];
    if (!instance.enabled)
      continue;
    const std::size_t mask_bytes =
        static_cast<std::size_t>(instance.mask_region.width) * instance.mask_region.height;
    if (mask_bytes != 0U && instance.mask.size() == mask_bytes) {
      std::memcpy(masks + packed.mask_offset, instance.mask.data(), mask_bytes);
    } else if (mask_bytes != 0U && !instance.mask_runs.empty()) {
      std::size_t write = packed.run_value_offset;
      for (const ManualOverlayMaskRun run : instance.mask_runs) {
        runs[write++] = run.offset;
        runs[write++] = run.length;
      }
    }
    if (snapshot.renderer_mode != SemanticRenderer::Iced) {
      std::size_t write = packed.polyline_value_offset;
      for (const ManualOverlayPoint point : instance.polyline_points) {
        points[write++] = point.x;
        points[write++] = point.y;
      }
      write = packed.point_value_offset;
      for (const ManualOverlayPoint point : instance.points) {
        points[write++] = point.x;
        points[write++] = point.y;
      }
      write = packed.edge_value_offset;
      for (const ManualOverlayEdge edge : instance.skeleton_edges) {
        edges[write++] = edge.source_index;
        edges[write++] = edge.target_index;
      }
    }
  }
  for (const auto& payload : payloads)
    if (scope.Record(payload.storage.Enqueue(payload.bytes, slot.target.stream)) != cudaSuccess)
      return PrepareResult::CudaFailure;
  return PrepareResult::Ready;
}

bool LiveManualOverlayWorker::render_snapshot(const ManualOverlayDocumentSnapshot& snapshot,
                                              Slot& slot, const std::size_t instance_count) {
  auto scope = cuda_.scope();
  if (!scope)
    return false;
  cudaError_t status = scope.Record(
      cudaMemset2DAsync(reinterpret_cast<void*>(slot.target.rgba), slot.target.pitch, 0,
                        static_cast<std::size_t>(width_) * 4U, height_, slot.target.stream));
  bool has_content = false;
  const raster::MutableBytes target{reinterpret_cast<std::uint8_t*>(slot.target.rgba),
                                    slot.target.pitch, static_cast<int>(width_),
                                    static_cast<int>(height_)};
  for (std::size_t index = 0U; index < instance_count && status == cudaSuccess; ++index) {
    // CLEANUP-IGNORE: This enabled-instance prefix belongs to separate packing and rendering passes with different storage and failure behavior.
    const ManualOverlayInstance& instance = instance_at(snapshot, index);
    const PackedInstance& packed = slot.packed[index];
    if (!instance.enabled)
      continue;
    const std::array<std::uint8_t, 3> color =
        instance.style.has_value()
            ? std::array<std::uint8_t, 3>{instance.style->r, instance.style->g, instance.style->b}
            : manual_overlay_category_color(instance.category_index);
    const std::uint8_t alpha = instance.style.has_value() ? instance.style->alpha : 97U;
    const int thickness =
        std::max(1, instance.style.has_value() ? instance.style->line_thickness : 2);
    const int radius = std::max(1, instance.style.has_value() ? instance.style->point_radius : 3);
    const std::size_t mask_bytes =
        static_cast<std::size_t>(instance.mask_region.width) * instance.mask_region.height;
    if (mask_bytes != 0U && instance.mask.size() == mask_bytes) {
      status = scope.Record(raster::raster_mask_rgba(
          {.overlay = {offset_rgba(slot.target.rgba, slot.target.pitch, instance.mask_region),
                       slot.target.pitch, static_cast<int>(instance.mask_region.width),
                       static_cast<int>(instance.mask_region.height)},
           .mask = slot.masks.Device<const std::uint8_t>(packed.mask_offset),
           .color = {color[0], color[1], color[2], alpha},
           .stream = slot.target.stream}));
      has_content = true;
    } else if (mask_bytes != 0U && !instance.mask_runs.empty()) {
      const auto* run_pairs =
          slot.runs.Device<const std::uint32_t>(packed.run_value_offset * sizeof(std::uint32_t));
      if (packed.deferred_mask_projection.has_value()) {
        const auto& projection = *packed.deferred_mask_projection;
        status = scope.Record(
            static_cast<cudaError_t>(annotation::draw_deferred_manual_mask_runs_rgba_pitched(
                projection.mapping,
                offset_rgba(slot.target.rgba, slot.target.pitch, instance.mask_region),
                slot.target.pitch, static_cast<int>(instance.mask_region.width),
                static_cast<int>(instance.mask_region.height), run_pairs, projection.run_count,
                projection.region.capture_x, projection.region.capture_y, color[0], color[1],
                color[2], alpha, reinterpret_cast<std::uintptr_t>(slot.target.stream))));
      } else {
        status = scope.Record(raster::raster_mask_runs_rgba(
            {.overlay = {offset_rgba(slot.target.rgba, slot.target.pitch, instance.mask_region),
                         slot.target.pitch, static_cast<int>(instance.mask_region.width),
                         static_cast<int>(instance.mask_region.height)},
             .run_pairs = run_pairs,
             .run_count = static_cast<std::uint32_t>(instance.mask_runs.size()),
             .color = {color[0], color[1], color[2], alpha},
             .stream = slot.target.stream}));
      }
      has_content = true;
    }
    if (snapshot.renderer_mode != SemanticRenderer::Iced && instance.polyline_points.size() >= 2U &&
        status == cudaSuccess) {
      status = scope.Record(raster::raster_polyline_rgba(
          {.overlay = target,
           .points = {slot.points.Device<const int>(packed.polyline_value_offset * sizeof(int)),
                      static_cast<int>(instance.polyline_points.size())},
           .closed = instance.polyline_closed,
           .color = {color[0], color[1], color[2]},
           .thickness = thickness,
           .stream = slot.target.stream}));
      has_content = true;
    }
    if (snapshot.renderer_mode != SemanticRenderer::Iced && !instance.skeleton_edges.empty() &&
        !instance.points.empty() && status == cudaSuccess) {
      status = scope.Record(raster::raster_skeleton_rgba(
          {.overlay = target,
           .points = {slot.points.Device<const int>(packed.point_value_offset * sizeof(int)),
                      static_cast<int>(instance.points.size())},
           .edges = {slot.edges.Device<const std::uint32_t>(packed.edge_value_offset *
                                                            sizeof(std::uint32_t)),
                     static_cast<int>(instance.skeleton_edges.size())},
           .color = {color[0], color[1], color[2]},
           .thickness = thickness,
           .stream = slot.target.stream}));
      has_content = true;
    }
    // CLEANUP-IGNORE: Skeleton edges and standalone point glyphs are distinct raster primitives with separate
    // buffers.
    if (snapshot.renderer_mode != SemanticRenderer::Iced && !instance.points.empty() &&
        status == cudaSuccess) {
      status = scope.Record(raster::raster_points_rgba(
          {.overlay = target,
           .points = {slot.points.Device<const int>(packed.point_value_offset * sizeof(int)),
                      static_cast<int>(instance.points.size())},
           .radius = radius,
           .color = {color[0], color[1], color[2],
                     instance.style.has_value() ? instance.style->alpha : std::uint8_t{240U}},
           .stream = slot.target.stream}));
      has_content = true;
    }
    if (snapshot.renderer_mode != SemanticRenderer::Iced && box_has_area(instance.box) &&
        status == cudaSuccess) {
      status = scope.Record(raster::raster_box_outline_rgba(
          {.overlay = target,
           .box = {instance.box.x1, instance.box.y1, instance.box.x2, instance.box.y2},
           .color = {color[0], color[1], color[2]},
           .thickness = thickness,
           .stream = slot.target.stream}));
      has_content = true;
      if (status == cudaSuccess && instance.style.has_value() && instance.style->draw_handles)
        status = scope.Record(raster::raster_selection_handles_rgba(
            {.overlay = target,
             .box = {instance.box.x1, instance.box.y1, instance.box.x2, instance.box.y2},
             .handle_radius = std::max(1, instance.style->handle_radius),
             .color = {color[0], color[1], color[2], instance.style->alpha},
             .stream = slot.target.stream}));
    }
  }
  if (status == cudaSuccess && snapshot.renderer_mode != SemanticRenderer::Iced &&
      snapshot.selected_instance.has_value() &&
      *snapshot.selected_instance < snapshot.instances.size()) {
    const ManualOverlayInstance& selected = snapshot.instances[*snapshot.selected_instance];
    if (box_has_area(selected.box)) {
      status = scope.Record(raster::raster_selection_handles_rgba(
          {.overlay = target,
           .box = {selected.box.x1, selected.box.y1, selected.box.x2, selected.box.y2},
           .handle_radius = 4,
           .color = {255U, 220U, 96U, 240U},
           .stream = slot.target.stream}));
      has_content = true;
    }
  }
  if (status == cudaSuccess && snapshot.renderer_mode != SemanticRenderer::Iced &&
      snapshot.brush_preview.has_value()) {
    const ManualOverlayBrushPreview& brush = *snapshot.brush_preview;
    auto* host = slot.brush.Host<int>();
    const double brush_radius = static_cast<double>(std::max(1, brush.radius));
    for (std::size_t index = 0; index < kManualOverlayBrushSegments; ++index) {
      const double theta =
          kTwoPi * static_cast<double>(index) / static_cast<double>(kManualOverlayBrushSegments);
      host[index * 2] = static_cast<int>(
          std::lround(static_cast<double>(brush.capture_x) + std::cos(theta) * brush_radius));
      host[index * 2 + 1] = static_cast<int>(
          std::lround(static_cast<double>(brush.capture_y) + std::sin(theta) * brush_radius));
    }
    status = scope.Record(slot.brush.Enqueue(kBrushBytes, slot.target.stream));
    if (status == cudaSuccess)
      status = scope.Record(raster::raster_polyline_rgba(
          {.overlay = target,
           .points = {slot.brush.Device<const int>(), kManualOverlayBrushSegments},
           .closed = true,
           .color = {brush.erase ? std::uint8_t{255U} : std::uint8_t{128U},
                     brush.erase ? std::uint8_t{128U} : std::uint8_t{255U},
                     brush.erase ? std::uint8_t{128U} : std::uint8_t{170U}},
           .thickness = 2,
           .stream = slot.target.stream}));
    has_content = true;
  }
  slot.has_content = has_content;
  return status == cudaSuccess;
}

bool LiveManualOverlayWorker::render_pending() {
  if (!running_.load(std::memory_order_acquire))
    return false;
  for (std::uint32_t i = 0; i < slot_count_; ++i) {
    auto& slot = slots_[i];
    if (!slot_state_is(slot.state, SlotState::Completing))
      continue;
    if (slot.generation > published_.generation) {
      published_ = {static_cast<int>(i), slot.generation};
      publish_live_slot_state(slot.state, SlotState::Published);
    } else
      publish_slot(slot, SlotState::Free);
  }
  const auto snapshot = document_.snapshot_if_changed(consumed_generation_);
  if (snapshot == nullptr)
    return false;
  const SlotReservation reservation = reserve();
  if (!reservation)
    return false;
  Slot& slot = *reservation.slot;
  std::size_t instance_count = 0U;
  const PrepareResult prepared = prepare_uploads(*snapshot, slot, &instance_count);
  if (prepared == PrepareResult::Refused) {
    consumed_generation_ = snapshot->generation;
    publish_slot(slot, SlotState::Free);
    return true;
  }
  const auto settle_failure = [&](LiveCudaCommandScope& scope) {
    const bool synchronized =
        scope && scope.Record(cudaStreamSynchronize(slot.target.stream)) == cudaSuccess;
    consumed_generation_ = snapshot->generation;
    publish_slot(slot, synchronized ? SlotState::Free : SlotState::Terminal);
    return false;
  };
  if (prepared == PrepareResult::CudaFailure || !render_snapshot(*snapshot, slot, instance_count)) {
    auto scope = cuda_.scope();
    return settle_failure(scope);
  }
  auto scope = cuda_.scope();
  if (!scope) {
    consumed_generation_ = snapshot->generation;
    publish_slot(slot, SlotState::Terminal);
    return false;
  }
  slot.generation = snapshot->generation;
  cudaError_t status = scope.Record(cudaEventRecord(slot.target.ready, slot.target.stream));
  if (status == cudaSuccess)
    status = scope.Record(cudaLaunchHostFunc(slot.target.stream, RenderComplete, &slot));
  if (status != cudaSuccess)
    return settle_failure(scope);
  consumed_generation_ = snapshot->generation;
  return true;
}

void CUDART_CB LiveManualOverlayWorker::RenderComplete(void* context) noexcept {
  auto& slot = *static_cast<Slot*>(context);
  complete_live_upload(slot);
}

bool LiveManualOverlayWorker::try_acquire(Revision revision, OverlayView* output) {
  // CLEANUP-IGNORE: Published-slot lookup precedes distinct raw-frame and overlay lease construction; slot-state transition is already shared.
  if (output == nullptr)
    return false;
  const int index = revision.slot;
  if (index < 0 || index >= static_cast<int>(slot_count_) || published_.slot != index)
    return false;
  Slot& slot = slots_[static_cast<std::uint32_t>(index)];
  if (slot.generation != revision.generation ||
      !transition_slot_state(slot.state, SlotState::Published, SlotState::Acquired))
    return false;
  *output = {.custody = {slots_, &slot},
             .generation = slot.generation,
             .slot = slot.index,
             .frame = {},
             .rgba = slot.target.rgba,
             .pitch_bytes = slot.target.pitch,
             .width = width_,
             .height = height_,
             .ready = slot.target.ready,
             .stream = slot.target.stream,
             .has_content = slot.has_content};
  return true;
}

void LiveManualOverlayWorker::release(const std::uint32_t index, bool notify) noexcept {
  if (index >= slot_count_) {
    cuda_.Record(cudaErrorUnknown);
    return;
  }
  Slot& slot = slots_[index];
  if (running_.load(std::memory_order_acquire) &&
      transition_slot_state(slot.state, SlotState::Acquired, SlotState::Published)) {
    if (notify)
      ready_->notify();
    return;
  }
  if (!claim_live_slot(slot.state, SlotState::Acquired)) {
    cuda_.Record(cudaErrorUnknown);
    return;
  }
  publish_slot(slot, SlotState::Free);
  ready_->notify();
}

void LiveManualOverlayWorker::terminalize(const std::uint32_t index) noexcept {
  Slot* const slot = index < slot_count_ ? &slots_[index] : nullptr;
  // CLEANUP-IGNORE: Slot claiming is already shared; analysis and manual-overlay owners retain their distinct terminal publication and notification effects.
  if (!claim_acquired_live_slot(slot == nullptr ? nullptr : &slot->state, cuda_))
    return;
  publish_slot(*slot, SlotState::Terminal);
  ready_->notify();
}

void LiveManualOverlayWorker::set_ready_listener(std::function<void()> listener) {
  ready_->set_listener(std::move(listener));
}

void LiveManualOverlayWorker::destroy() noexcept {
  if (slots_ == nullptr)
    return;
  close_admission();
  ready_->set_listener({});
  auto scope = cuda_.scope();
  settle_slots(scope);
  auto slots = std::span(slots_.get(), slot_count_);
  const bool settled = scope && std::ranges::all_of(slots, [](const Slot& slot) {
                         return slot_state_is(slot.state, SlotState::Free);
                       });
  if (settled) {
    for (auto& slot : slots) {
      for (auto* payload : {&slot.masks, &slot.runs, &slot.points, &slot.edges, &slot.brush}) {
        static_cast<void>(scope.Record(payload->ReleaseHost()));
        static_cast<void>(scope.Record(payload->ReleaseDevice()));
      }
      slot.target.ReleaseSettled(scope);
    }
  }
  retirement_.ReleaseOrQuarantine(std::move(slots_), scope.completion(settled));
}
}  // namespace mmltk::backend::media::live
