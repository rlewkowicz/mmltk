#include "detail/live_instance_drawing.h"
#include "live_decision.h"
#include "timing/live_measurement.h"
#include "live_analysis_measurement.h"
#include "backend/imaging/raster/image_operations.h"
#include "frameworks/gpu/image/image_source_binding.h"
#include "frameworks/gpu/image/image_types.h"
#include "frameworks/gpu/memory/device_dma_pool.h"
#include "frameworks/gpu/cuda/cuda_error.h"
#include "backend/imaging/raster/class_palette.h"
#include <algorithm>
#include <cstring>
#include <stdexcept>
#include <cmath>
#include <spdlog/spdlog.h>
import mmltk.backend.imaging.raster;
import mmltk.common.logging.mmltk_logging;

namespace mmltk::backend::media::live {
/// Provides image conversion and overlay rasterization for retained Live frames.
namespace raster = imaging::raster;

namespace {
/// Compose matching clean and optional RGBA overlay planes, rejecting invalid sizes and
/// incompatible in-place formats.
void compose_clean(gpu::ImagePlaneView clean, gpu::ImagePlaneView overlay,
                   gpu::ImagePlaneView target, std::uintptr_t stream) {
  if (!clean.valid() || !target.valid() || clean.descriptor.width != target.descriptor.width ||
      clean.descriptor.height != target.descriptor.height ||
      (clean.data == target.data && clean.descriptor.format != target.descriptor.format) ||
      (overlay.data && (!overlay.valid() || overlay.descriptor.format != gpu::ImageFormat::Rgba8 ||
                        overlay.descriptor.width != target.descriptor.width ||
                        overlay.descriptor.height != target.descriptor.height)))
    throw std::invalid_argument("Live composition plane mismatch");
  const raster::BgrComposition work{reinterpret_cast<const std::uint8_t*>(clean.data),
                                    clean.descriptor.pitch_bytes,
                                    reinterpret_cast<const std::uint8_t*>(overlay.data),
                                    overlay.descriptor.pitch_bytes,
                                    reinterpret_cast<std::uint8_t*>(target.data),
                                    target.descriptor.pitch_bytes,
                                    target.descriptor.width,
                                    target.descriptor.height,
                                    clean.descriptor,
                                    target.descriptor.format};
  gpu::ensure_cuda_ok(static_cast<cudaError_t>(raster::compose_bgr(work, stream)),
                      "compose direct Live output");
}

/// Queue clean conversion to RGBA at the original dimensions and account for bytes on successful
/// submission.
cudaError_t expand_clean(gpu::ImagePlaneView source, CUdeviceptr output, std::size_t output_pitch,
                         cudaStream_t stream) noexcept {
  const auto& input = source.descriptor;
  const auto width = static_cast<int>(input.width), height = static_cast<int>(input.height);
  const auto status = static_cast<cudaError_t>(raster::scale_bgr_to_rgba(
      reinterpret_cast<const std::uint8_t*>(source.data), input.pitch_bytes, width, height,
      reinterpret_cast<std::uint8_t*>(output), output_pitch, width, height,
      reinterpret_cast<std::uintptr_t>(stream), input));
  if (status == cudaSuccess)
    if (auto* window = performance::LiveMeasurement::active())
      window->copies[performance::CopyMetric::clean_conversion].add(std::size_t(width) * 4, height);
  return status;
}

/// Check whether selected box or mask drawing has completed annotation input.
bool draws_instances(const LiveAnalyzedInput& input) noexcept {
  return input.completion && input.annotations() &&
         (input.display.boxes ||
          (input.display.masks &&
           ((input.decisions && input.decisions->refined) ||
            std::ranges::any_of(*input.annotations(),
                                &ml::runtime::AnalysisAnnotationStorage::masks_available))));
}

/// Initialize or expand a pixel rectangle to enclose the next drawing bounds.
void include_bounds(std::array<float, 4>& accumulated, const std::array<float, 4>& bounds,
                    bool first) noexcept {
  if (first)
    accumulated = bounds;
  else
    for (std::size_t axis = 0; axis < 2; ++axis) {
      accumulated[axis] = std::min(accumulated[axis], bounds[axis]);
      accumulated[axis + 2] = std::max(accumulated[axis + 2], bounds[axis + 2]);
    }
}

/// Trace observed and displayed geometry for visible group members and supported authored masks.
void observe_geometry(const LiveAnalyzedInput& input) {
  common::logging::observe("live", spdlog::level::trace, [&](auto& log) {
    const auto& source = *input.source();
    const auto& decisions = *input.decisions;
    log.trace(
        R"({{"event":"live.mask.frame","session":{},"frame":{},"model":{},"policy":{},"view":{},"visible":{},"authored":{},"assist_refused":{}}})",
        source.frame.session, source.frame.sequence, input.generation(), decisions.policy->revision,
        decisions.view.revision,
        std::ranges::count(decisions.candidates, true, &LiveDecision::display),
        decisions.authored.size(), !decisions.assist_failure.empty());
    const auto emit = [&](const char* kind, std::int32_t category, std::size_t candidate,
                          std::uint64_t track, std::uint32_t layer,
                          const std::array<float, 4>& observed,
                          const std::array<float, 4>& displayed, imaging::VisualRegion placement,
                          std::uintptr_t storage, bool clipped) {
      log.trace(
          R"({{"event":"live.mask.geometry","session":{},"frame":{},"policy":{},"kind":"{}","class":{},"allowed_regions":{},"candidate":{},"track":{},"layer":{},"observed":[{},{},{},{}],"displayed":[{},{},{},{}],"placement":[{},{},{},{}],"storage":{},"clipped":{}}})",
          source.frame.session, source.frame.sequence, decisions.policy->revision, kind, category,
          decisions.policy->Class(category).allowed.size(), candidate, track, layer, observed[0],
          observed[1], observed[2], observed[3], displayed[0], displayed[1], displayed[2],
          displayed[3], placement.x, placement.y, placement.width, placement.height, storage,
          clipped);
    };
    for (const auto& group : decisions.groups) {
      const auto& shown = decisions.candidates[group.representative];
      if (!shown.display)
        continue;
      for (const auto member : decisions.Members(group)) {
        const auto& d = decisions.candidates[member];
        const auto instance =
            input.completion->candidates()->regions()[d.region].Instance(d.candidate);
        const auto* refined = decisions.Refinement(member);
        emit(refined ? "refined" : "model", d.class_reference, member, shown.track_id, 0, group.box,
             shown.display_box.value_or(group.box), refined ? refined->area : instance.placement,
             reinterpret_cast<std::uintptr_t>(refined ? refined->mask : instance.mask),
             refined && refined->clipped);
      }
    }
    for (const auto& authored : decisions.authored) {
      if (!authored.HasSupport())
        continue;
      const auto box = authored.Instance().box;
      emit("authored", authored.class_reference, 0, 0, authored.layer.value, box, box,
           authored.mask.area, reinterpret_cast<std::uintptr_t>(authored.mask.mask),
           authored.mask.clipped);
    }
  });
}
}  // namespace

void LiveInstanceDrawing::Prepare(const LiveAnalyzedInput& input) {
  if (input.completion && !input.HasFinalDecisions())
    throw std::invalid_argument(input.decisions && !input.decisions->assist_failure.empty()
                                    ? input.decisions->assist_failure
                                    : "Live drawing requires final decisions for its exact frame");
  if (!draws_instances(input) ||
      std::ranges::any_of(*input.annotations(),
                          [](const auto& region) { return region.count.pending(); }) ||
      !input.decisions) {
    visible_.reset();
    prepared_ = {};
    stacked_ = false;
    return;
  }
  const bool same_source = prepared_.SameSource(input.completion);
  if (same_source && prepared_.SameDecisions(input.decisions))
    return;
  // A new preview receipt can keep exactly the same geometry on a held frame.
  // Immutable source geometry plus equal membership fixes the observed group
  // bounds; candidate display boxes contain any subsequent tracking transform.
  if (const auto previous = prepared_.decisions.lock();
      same_source && previous && previous->policy == input.decisions->policy &&
      previous->tracking == input.decisions->tracking &&
      previous->refined == input.decisions->refined &&
      previous->candidates == input.decisions->candidates &&
      previous->group_members == input.decisions->group_members) {
    prepared_.decisions = input.decisions;
    return;
  }
  const auto& candidates = input.decisions->candidates;
  std::size_t total{};
  for (const auto& region : *input.annotations())
    total += region.count.value();
  if (candidates.size() != total)
    throw std::invalid_argument("Live display decisions differ from their candidates");
  const auto visible =
      static_cast<std::size_t>(std::ranges::count(candidates, true, &LiveDecision::display));
  const auto& authored = input.decisions->authored;
  regions_.assign(input.annotations()->size(), {});
  groups_.assign(total, nullptr);
  for (const auto& group : input.decisions->groups)
    for (const auto member : input.decisions->Members(group))
      groups_[member] = &group;
  draw_candidates_.clear();
  std::size_t candidate_ordinal{};
  std::size_t rectangle_count{};
  for (std::size_t r = 0; r < regions_.size(); ++r) {
    auto& draw = regions_[r];
    draw.boxes = draw_candidates_.size();
    draw.color_row = candidate_ordinal;
    for (std::size_t i = 0; i < (*input.annotations())[r].count.value(); ++i, ++candidate_ordinal) {
      const auto* group = groups_[candidate_ordinal];
      const auto& candidate = candidates[candidate_ordinal];
      const auto& shown = candidates[group ? group->representative : candidate_ordinal];
      const bool mask = shown.display && (!candidate.duplicate || group);
      if (!candidate.display && !mask)
        continue;
      draw_candidates_.push_back({candidate_ordinal, i, candidate.display, mask});
      rectangle_count += input.decisions->policy->Class(candidate.class_reference).allowed.size();
    }
    draw.instances = draw_candidates_.size() - draw.boxes;
  }
  draw_count_ = draw_candidates_.size();
  stacked_ = input.decisions->policy->MasksStacked() && (draw_count_ || !authored.empty());
  if (draw_count_ || !authored.empty()) {
    mask_indices_offset_ = draw_count_ * sizeof(std::uint32_t);
    source_indices_offset_ = 2 * mask_indices_offset_;
    boxes_offset_ = (source_indices_offset_ + mask_indices_offset_ + 7U) & ~std::size_t{7};
    transforms_offset_ = boxes_offset_ + draw_count_ * sizeof(std::array<float, 4>);
    patches_offset_ = transforms_offset_ + draw_count_ * sizeof(std::array<float, 4>);
    clips_offset_ = patches_offset_ + draw_count_ * sizeof(raster::MaskPatch);
    clip_rectangles_offset_ =
        clips_offset_ + (draw_count_ + authored.size()) * sizeof(raster::RegionClip);
    for (const auto& mask : authored)
      rectangle_count += input.decisions->policy->Class(mask.class_reference).allowed.size();
    orders_offset_ = clip_rectangles_offset_ + rectangle_count * sizeof(raster::IntRect);
    upload_bytes_ = orders_offset_ + (stacked_ ? draw_count_ * sizeof(std::uint32_t) : 0);
    const auto joined =
        input.completion->provenance() &&
        input.completion->catalog().domain == data::catalog::ClassReferenceDomain::Foreground;
    colors_offset_ = joined ? upload_bytes_ : 0;
    if (joined)
      upload_bytes_ = (upload_bytes_ + total * 3 + 3U) & ~std::size_t{3};
    const auto bytes =
        upload_bytes_ + (stacked_ ? std::size_t(input.source()->width) * input.source()->height *
                                        sizeof(std::uint32_t)
                                  : 0);
    const auto host_bytes = std::max(upload_bytes_, std::size_t{1});
    if (!geometry_.Fits(host_bytes, bytes))
      prepared_ = {};
    if (!geometry_.Pinned().try_ensure_settled_bytes(host_bytes))
      throw std::bad_alloc{};
    const auto grown = geometry_.PrepareDevice(bytes);
    gpu::ensure_cuda_ok(grown.failure, grown.allocation_failed() ? "allocate Live display indices"
                                                                 : "replace Live display indices");
    if (joined) {
      auto* colors = geometry_.Host<std::byte>(colors_offset_);
      for (const auto& region : input.completion->candidates()->regions()) {
        if (!region.count)
          continue;
        std::memcpy(colors, region.colors_rgb.data(), region.colors_rgb.size_bytes());
        colors += region.colors_rgb.size_bytes();
      }
    }
    auto* indices = geometry_.Host<std::uint32_t>();
    auto* masks = geometry_.Host<std::uint32_t>(mask_indices_offset_);
    auto* sources = geometry_.Host<std::uint32_t>(source_indices_offset_);
    auto* boxes = geometry_.Host<std::array<float, 4>>(boxes_offset_);
    auto* transforms = geometry_.Host<std::array<float, 4>>(transforms_offset_);
    auto* patches = geometry_.Host<raster::MaskPatch>(patches_offset_);
    auto* clips = geometry_.Host<raster::RegionClip>(clips_offset_);
    auto* rectangles = geometry_.Host<raster::IntRect>(clip_rectangles_offset_);
    const auto* device_rectangles =
        geometry_.Device<const raster::IntRect>(clip_rectangles_offset_);
    std::size_t next_rectangle{};
    const auto clip = [&](std::size_t index, std::int32_t category,
                          imaging::VisualRegion origin = {}) {
      const auto& allowed = input.decisions->policy->Class(category).allowed;
      clips[index] = {device_rectangles + next_rectangle,
                      static_cast<std::uint32_t>(allowed.size()), static_cast<int>(origin.x),
                      static_cast<int>(origin.y)};
      const auto sampled = input.decisions->policy->binding.sampled;
      for (const auto& rule : allowed) {
        const auto area = rule.area;
        const auto x = static_cast<int>(area.x) - static_cast<int>(sampled.x),
                   y = static_cast<int>(area.y) - static_cast<int>(sampled.y);
        rectangles[next_rectangle++] = {x, y, x + static_cast<int>(area.width),
                                        y + static_cast<int>(area.height)};
      }
    };
    auto* orders = stacked_ ? geometry_.Host<std::uint32_t>(orders_offset_) : nullptr;
    std::size_t next{}, next_mask{};
    for (std::size_t r = 0; r < regions_.size(); ++r) {
      auto& draw = regions_[r];
      draw.offset = next;
      draw.masks = next_mask;
      for (std::size_t local = 0; local < draw.instances; ++local) {
        const auto compact = draw.boxes + local;
        const auto& entry = draw_candidates_[compact];
        const auto ordinal = entry.ordinal;
        const auto i = entry.source;
        sources[compact] = static_cast<std::uint32_t>(i);
        clip(compact, candidates[ordinal].class_reference);
        if (orders)
          orders[compact] =
              input.decisions->policy->Class(candidates[ordinal].class_reference).mask_order;
        const auto original = input.completion->candidates()->regions()[r].Instance(i).box;
        const auto* group = groups_[ordinal];
        const auto& shown = candidates[group ? group->representative : ordinal];
        const auto observed = group ? group->box : original;
        const auto display = shown.display_box.value_or(observed);
        boxes[compact] = candidates[ordinal].display_box.value_or(original);
        const auto& area = (*input.annotations())[r].source_region;
        patches[compact] = {};
        std::array<float, 4> support{0, 0, float(area.width), float(area.height)};
        if (input.decisions->refined) {
          const auto& target = input.decisions->refined->targets[ordinal];
          if (target.mask) {
            patches[compact] = {target.mask, target.area.x - area.x, target.area.y - area.y,
                                target.area.width, target.area.height};
            const auto& b = target.bounds;
            support = {float(b.x) - float(area.x), float(b.y) - float(area.y),
                       float(b.x + b.width) - float(area.x), float(b.y + b.height) - float(area.y)};
          }
        }
        const auto sx =
            group ? (observed[2] - observed[0]) / std::max(display[2] - display[0], .001F) : 1.F;
        const auto sy =
            group ? (observed[3] - observed[1]) / std::max(display[3] - display[1], .001F) : 1.F;
        transforms[compact] = {
          sx, sy, (group ? observed[0] - display[0] * sx : 0.F) - static_cast<float>(area.x),
          (group ? observed[1] - display[1] * sy : 0.F) - static_cast<float>(area.y)};
        if (entry.mask) {
          const auto& transform = transforms[compact];
          // The completed mask already supplies tight bounds. Project that support,
          // with one pixel for sampling roundoff, instead of rasterizing the crop.
          const std::array<float, 4> bounds{
            (support[0] - transform[2]) / sx - 1, (support[1] - transform[3]) / sy - 1,
            (support[2] - transform[2]) / sx + 1, (support[3] - transform[3]) / sy + 1};
          include_bounds(draw.mask_bounds, bounds, !draw.mask_count);
          masks[next_mask++] = static_cast<std::uint32_t>(local);
          ++draw.mask_count;
        }
        if (!entry.box)
          continue;
        const auto& box = boxes[compact];
        // Raster edges include the outer two pixels and the inclusive far edge.
        // Captions belong to Iced and need no native glyph coverage.
        const std::array<float, 4> box_bounds{std::floor(box[0]) - 2, std::floor(box[1]) - 2,
                                              std::ceil(box[2]) + 3, std::ceil(box[3]) + 3};
        include_bounds(draw.box_bounds, box_bounds, !draw.count);
        indices[next++] = static_cast<std::uint32_t>(local);
        ++draw.count;
      }
    }
    for (std::size_t i = 0; i < authored.size(); ++i)
      clip(draw_count_ + i, authored[i].class_reference, authored[i].mask.area);
    upload_ = true;
  } else
    upload_ = false;
  prepared_ = {input.completion, input.decisions};
  visible_ = visible;
  observe_geometry(input);
}

gpu::ImageSourceBinding LiveInstanceDrawing::RetainSource(const DeviceFrameLease& frame) {
  if (!frame || !frame->source)
    return {};
  const auto& source = *frame->source;
  if (!source || !frame->valid() || frame->pixels < source.address)
    throw std::invalid_argument("Live source reader expired");
  const auto& request = source.lease.grant().request;
  if (frame->pixels - source.address < request.view.offset ||
      frame->pitch_bytes != request.view.shape.row_bytes ||
      request.view.shape.channels != frame->clean_order)
    throw std::invalid_argument("Live frame layout differs from the captured source");
  const auto delta = frame->pixels - source.address - request.view.offset;
  const auto stride = frame->pixel_stride();
  if (delta >= request.key.useful_bytes || (delta % frame->pitch_bytes) % stride)
    throw std::invalid_argument("Live source is not pixel aligned");
  const auto cropped = request.view.crop(
      {static_cast<unsigned>((delta % frame->pitch_bytes) / stride),
       static_cast<unsigned>(delta / frame->pitch_bytes), frame->width, frame->height},
      request.key.useful_bytes);
  if (!cropped)
    throw std::invalid_argument("Live crop exceeds the original capture grant");
  gpu::ImageSourceBinding result{
    .read = {frame, frame->source},
    .view = *cropped,
    .convert =
        [](gpu::ImagePlaneView src, gpu::ImagePlaneView dst, std::uintptr_t stream) {
          if (!src.valid() || !dst.valid() || src.descriptor.width != dst.descriptor.width ||
              src.descriptor.height != dst.descriptor.height)
            throw std::invalid_argument("Live clean conversion has incompatible planes");
          if (dst.descriptor.format == gpu::ImageFormat::Rgba8)
            gpu::ensure_cuda_ok(expand_clean(src, dst.data, dst.descriptor.pitch_bytes,
                                             reinterpret_cast<cudaStream_t>(stream)),
                                "convert retained clean image");
          else
            compose_clean(src, {}, dst, stream);
        },
    .compose = compose_clean,
    .requested_order = frame->requested_order};
  const auto arrival = frame->arrival;
  if (performance::AnalysisMeasurement::source(arrival)) {
    result.probe = {
      arrival.session, arrival.ordinal,
      arrival.ingress_ns ? arrival.ingress_ns : arrival.monotonic_ns, 0,
      [](const gpu::ImageTransferProbe& origin, gpu::ImageTransferSample sample) noexcept {
        auto* measurement = performance::LiveMeasurement::configured();
        auto* window = measurement ? measurement->at(origin.origin_ns) : nullptr;
        auto* analysis = performance::AnalysisMeasurement::at(window);
        if (!analysis)
          return;
        analysis->operations.add({origin.session, origin.ordinal, sample});
        if (!sample.completed)
          return;
        /// Classifies direct pixel submissions for per-window byte accounting.
        using enum performance::CopyMetric;
        const auto metric = sample.operation == gpu::ImagePixelTransfer::Snapshot  ? preimage
                            : sample.operation == gpu::ImagePixelTransfer::Restore ? restoration
                            : sample.operation == gpu::ImagePixelTransfer::InPlace ? in_place
                                                                                   : composition;
        window->copies[metric].add(sample.write_bytes, 1);
      }};
  }
  gpu::ImagePlaneView plane{};
  if (!result.valid(&plane) || plane.data != frame->pixels ||
      plane.descriptor.pitch_bytes != frame->pitch_bytes)
    throw std::invalid_argument("Live source descriptor does not identify captured pixels");
  return result;
}

cudaError_t LiveInstanceDrawing::Release() noexcept {
  const auto device = geometry_.ReleaseDevice();
  const auto host = geometry_.ReleaseHost();
  return device == cudaSuccess ? host : device;
}

cudaError_t LiveInstanceDrawing::Enqueue(const LiveAnalyzedInput& input, CUdeviceptr clean,
                                         std::size_t clean_pitch, CUdeviceptr semantic,
                                         std::size_t semantic_pitch, cudaStream_t stream,
                                         imaging::VisualExtent* transparent_extent,
                                         std::size_t* semantic_clear_bytes) noexcept {
  if (semantic_clear_bytes)
    *semantic_clear_bytes = 0U;
  if (input.completion &&
      (!input.HasFinalDecisions() ||
       (draws_instances(input) && (!visible_ || prepared_.source.lock() != input.completion ||
                                   prepared_.decisions.lock() != input.decisions))))
    return cudaErrorInvalidValue;
  const auto& source = *input.source();
  cudaError_t status = cudaStreamWaitEvent(stream, source.ready, 0U);
  if (source.source) {
    if (clean != source.pixels || clean_pitch != source.pitch_bytes)
      return cudaErrorInvalidValue;
  } else if (status == cudaSuccess) {
    const auto format =
        gpu::ImagePlaneDescriptor::u8_format(gpu::SourceLayout::Packed, source.clean_order);
    if (!format)
      return cudaErrorInvalidValue;
    status = expand_clean({source.pixels,
                           {gpu::ImagePlaneKind::Clean, *format, source.width, source.height,
                            source.pitch_bytes, 0, source.remaining_bytes()}},
                          clean, clean_pitch, stream);
  }
  const bool already_clear = transparent_extent && transparent_extent->width >= source.width &&
                             transparent_extent->height >= source.height;
  const auto covered =
      already_clear ? *transparent_extent : imaging::VisualExtent{source.width, source.height};
  if (transparent_extent)
    *transparent_extent = {};
  bool writes_semantic = false;
  if (status == cudaSuccess && !already_clear) {
    const auto row_bytes = static_cast<std::size_t>(source.width) * 4U;
    status = cudaMemset2DAsync(reinterpret_cast<void*>(semantic), semantic_pitch, 0, row_bytes,
                               source.height, stream);
    if (status == cudaSuccess && semantic_clear_bytes)
      *semantic_clear_bytes = row_bytes * source.height;
  }
  if (status == cudaSuccess)
    common::logging::observe("live", spdlog::level::trace, [&](auto& log) {
      log.trace(
          R"({{"event":"live.semantic.clear","session":{},"frame":{},"width":{},"height":{},"bytes":{}}})",
          source.frame.session, source.frame.sequence, source.width, source.height,
          already_clear ? 0ULL
                        : static_cast<unsigned long long>(source.width) * source.height * 4U);
    });
  auto* owners = stacked_ ? geometry_.Device<std::uint32_t>(upload_bytes_) : nullptr;
  if (status == cudaSuccess && owners)
    status = cudaMemsetAsync(
        owners, 0, std::size_t(source.width) * source.height * sizeof(std::uint32_t), stream);
  if (status == cudaSuccess && draws_instances(input)) {
    if (upload_) {
      status = geometry_.Enqueue(upload_bytes_, stream);
      if (status != cudaSuccess)
        return status;
      upload_ = false;
      common::logging::observe("live", spdlog::level::trace, [&](auto& log) {
        log.trace(
            R"({{"event":"live.draw.geometry_upload","session":{},"frame":{},"candidates":{},"draw_rows":{},"bytes":{}}})",
            source.frame.session, source.frame.sequence, input.decisions->candidates.size(),
            draw_count_, upload_bytes_);
      });
    }
    // Merge all mask pieces before drawing representative boxes over them.
    for (const bool mask_pass : {true, false})
      for (std::size_t r = 0; r < input.annotations()->size() && status == cudaSuccess; ++r) {
        const auto& annotation = (*input.annotations())[r];
        const auto& display = input.display;
        if (mask_pass ? !(display.masks && (annotation.masks_available ||
                                            (input.decisions && input.decisions->refined)))
                      : !display.boxes)
          continue;
        const auto instance_count = annotation.count.value();
        const auto count = mask_pass ? regions_[r].mask_count : regions_[r].count;
        if (count) {
          const auto& area = annotation.source_region;
          const auto& bounds = mask_pass ? regions_[r].mask_bounds : regions_[r].box_bounds;
          const raster::IntRect coverage{
            static_cast<int>(
                std::clamp(std::floor(bounds[0]), 0.F, static_cast<float>(source.width))),
            static_cast<int>(
                std::clamp(std::floor(bounds[1]), 0.F, static_cast<float>(source.height))),
            static_cast<int>(
                std::clamp(std::ceil(bounds[2]), 0.F, static_cast<float>(source.width))),
            static_cast<int>(
                std::clamp(std::ceil(bounds[3]), 0.F, static_cast<float>(source.height)))};
          if (coverage.x2 <= coverage.x1 || coverage.y2 <= coverage.y1)
            continue;
          raster::InstanceOverlayRgbaWork inference_overlay{
            .overlay = {reinterpret_cast<std::uint8_t*>(semantic), semantic_pitch,
                        static_cast<int>(source.width), static_cast<int>(source.height)},
            .instances = {geometry_.Device<const float>(boxes_offset_) + regions_[r].boxes * 4,
                          colors_offset_ ? geometry_.Device<const std::uint8_t>(colors_offset_) +
                                               regions_[r].color_row * 3
                                         : reinterpret_cast<const std::uint8_t*>(
                                               annotation.colors_rgb.address),
                          reinterpret_cast<const int*>(annotation.class_references.address),
                          static_cast<int>(regions_[r].instances), nullptr},
            .masks = mask_pass && annotation.masks.element_type ==
                                      ml::runtime::AnalysisElementType::Uint8
                         ? reinterpret_cast<const bool*>(annotation.masks.address)
                         : nullptr,
            .mask_alpha = display.mask_alpha(),
            .box_thickness = !mask_pass && display.boxes ? 2 : 0,
            .stream = stream,
            .labels = false,
            .blend =
                mask_pass ? raster::OverlayBlend::MaximumAlpha : raster::OverlayBlend::SourceOver,
            .mask_logits = {mask_pass && annotation.masks.element_type !=
                                             ml::runtime::AnalysisElementType::Uint8
                                ? reinterpret_cast<const void*>(annotation.masks.address)
                                : nullptr,
                            annotation.masks.shape.extents[2], annotation.masks.shape.extents[1],
                            annotation.masks.element_type ==
                                ml::runtime::AnalysisElementType::Float16},
            .indices = geometry_.Device<const std::uint32_t>(mask_pass ? mask_indices_offset_ : 0) +
                       (mask_pass ? regions_[r].masks : regions_[r].offset),
            .index_count = static_cast<int>(count),
            .mask_projection =
                mask_pass
                    ? raster::MaskProjection{geometry_.Device<const float>(transforms_offset_) +
                                                 regions_[r].boxes * 4,
                                             area.width, area.height,
                                             geometry_.Device<const raster::MaskPatch>(
                                                 patches_offset_) +
                                                 regions_[r].boxes}
                    : raster::MaskProjection{},
            .region = coverage,
            .mask_stack =
                mask_pass && owners
                    ? raster::MaskStack{owners, source.width,
                                        geometry_.Device<const std::uint32_t>(orders_offset_) +
                                            regions_[r].boxes}
                    : raster::MaskStack{},
            .uniform_mask_color = display.neon_masks,
            .mask_color = {0, 255, 0},
            .allowed_regions =
                geometry_.Device<const raster::RegionClip>(clips_offset_) + regions_[r].boxes,
            .source_indices =
                geometry_.Device<const std::uint32_t>(source_indices_offset_) + regions_[r].boxes,
            .source_count = static_cast<int>(instance_count)};
          writes_semantic = true;
          status =
              static_cast<cudaError_t>(raster::raster_instance_overlay_rgba(inference_overlay));
        }
      }
  }
  if ((input.display.masks || input.display.boxes) && input.decisions &&
      input.completion->catalog().catalog) {
    for (std::size_t i = 0; i < input.decisions->authored.size(); ++i) {
      const auto& authored = input.decisions->authored[i];
      if (status != cudaSuccess)
        break;
      if (!authored.HasSupport())
        continue;
      const auto& mask = authored.mask;
      writes_semantic = true;
      auto clip = geometry_.Host<const raster::RegionClip>(clips_offset_)[draw_count_ + i];
      raster::RgbColor color;
      raster::color::class_color(authored.class_reference,
                                 static_cast<int>(input.completion->catalog().catalog->size()),
                                 color.r, color.g, color.b);
      const auto mask_color = input.display.neon_masks ? raster::RgbColor{0, 255, 0} : color;
      if (input.display.masks)
        status = static_cast<cudaError_t>(raster::raster_mask_rgba(
            {{reinterpret_cast<std::uint8_t*>(semantic) + mask.area.y * semantic_pitch +
                  mask.area.x * 4ULL,
              semantic_pitch, static_cast<int>(mask.area.width),
              static_cast<int>(mask.area.height)},
             mask.mask,
             {mask_color.r, mask_color.g, mask_color.b, input.display.mask_alpha()},
             stream,
             owners
                 ? raster::MaskStack{owners + std::size_t(mask.area.y) * source.width + mask.area.x,
                                     source.width, nullptr,
                                     input.decisions->policy->Class(authored.class_reference)
                                         .mask_order}
                 : raster::MaskStack{},
             clip}));
      if (status == cudaSuccess && input.display.boxes) {
        const auto b = mask.bounds;
        clip.origin_x = clip.origin_y = 0;
        status = static_cast<cudaError_t>(raster::raster_box_outline_rgba(
            {{reinterpret_cast<std::uint8_t*>(semantic), semantic_pitch,
              static_cast<int>(source.width), static_cast<int>(source.height)},
             {int(b.x), int(b.y), int(b.x + b.width), int(b.y + b.height)},
             color,
             2,
             stream,
             {0, 0, static_cast<int>(source.width), static_cast<int>(source.height)},
             clip}));
      }
    }
  }
  if (status == cudaSuccess && input.preview) {
    writes_semantic = true;
    status = static_cast<cudaError_t>(raster::composite_rgba(
        {{reinterpret_cast<std::uint8_t*>(semantic), semantic_pitch, int(source.width),
          int(source.height)},
         {input.preview->rgba, source.width * 4ULL, int(source.width), int(source.height)},
         stream,
         true}));
  }
  if (writes_semantic && input.decisions) {
    for (const auto r : input.decisions->Clip()) {
      if (status != cudaSuccess)
        break;
      status =
          cudaMemset2DAsync(reinterpret_cast<void*>(semantic + r.y * semantic_pitch + r.x * 4ULL),
                            semantic_pitch, 0, r.width * 4ULL, r.height, stream);
    }
  }
  if (status == cudaSuccess && !writes_semantic && transparent_extent)
    *transparent_extent = covered;
  return status;
}

cudaError_t LiveInstanceDrawing::DrawManual(const DeviceFrameView& source,
                                            const OverlayView& manual_overlay, CUdeviceptr semantic,
                                            std::size_t pitch, cudaStream_t stream) noexcept {
  cudaError_t status = cudaSuccess;
  if (manual_overlay.has_content) {
    const std::uint64_t right = static_cast<std::uint64_t>(source.region.x) + source.width;
    const std::uint64_t bottom = static_cast<std::uint64_t>(source.region.y) + source.height;
    if (right > manual_overlay.width || bottom > manual_overlay.height) {
      status = cudaErrorInvalidValue;
    } else {
      status = cudaStreamWaitEvent(stream, manual_overlay.ready, 0U);
    }
    if (status == cudaSuccess) {
      const CUdeviceptr manual_region =
          manual_overlay.rgba +
          static_cast<std::size_t>(source.region.y) * manual_overlay.pitch_bytes +
          static_cast<std::size_t>(source.region.x) * 4U;
      const raster::CompositeRgbaWork composite{
        .base_rgba = {reinterpret_cast<std::uint8_t*>(semantic), pitch,
                      static_cast<int>(source.width), static_cast<int>(source.height)},
        .overlay_rgba = {reinterpret_cast<const std::uint8_t*>(manual_region),
                         manual_overlay.pitch_bytes, static_cast<int>(source.width),
                         static_cast<int>(source.height)},
        .stream = stream,
        .preserve_alpha = true};
      status = static_cast<cudaError_t>(raster::composite_rgba(composite));
    }
  }
  return status;
}
}  // namespace mmltk::backend::media::live
