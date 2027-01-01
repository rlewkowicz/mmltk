#include "live_decision_worker.h"
#include "analysis/live_analysis_product.h"
#include "live_decision.h"
#include "live_detection_policy.h"
#include "timing/live_frame_pacer.h"
#include "frameworks/gpu/cuda/cuda_error.h"
#include "frameworks/gpu/cuda/cuda_high_water_allocation.h"
#include "frameworks/gpu/cuda/cuda_context_scope.h"
#include "frameworks/gpu/image/device_context.h"
#include "frameworks/gpu/image/image_failure.h"
#include "frameworks/gpu/image/image_types.h"
#include "common/system/time_utils.h"
#include <algorithm>
#include <array>
#include <bit>
#include <optional>
#include <span>
#include <ranges>
#include <stdexcept>
#include <cmath>
#include <numeric>
#include <inplace_vector>
#include <spdlog/spdlog.h>
import mmltk.backend.imaging.raster;
import mmltk.common.logging.mmltk_logging;

namespace mmltk::backend::media::live {
/// Provides device assist and mask rendering operations used in decision evaluation.
namespace raster = imaging::raster;

bool LiveFrameDecisions::Clipped(const LiveDetectionGroup& group) const {
  return std::ranges::any_of(Members(group), [&](auto i) {
    const auto* mask = Refinement(i);
    return mask && mask->clipped;
  });
}

const raster::AssistRefinement* LiveFrameDecisions::Refinement(std::size_t index) const {
  if (!refined || index >= candidates.size() || index >= refined->targets.size())
    return nullptr;
  const auto& target = refined->targets[index];
  return target.mask ? &target : nullptr;
}

namespace {
/// Retain an RGBA heatmap or render a white selection mask with the requested opacity on the
/// supplied stream.
void retain_preview(LiveAssistPlane& plane, const DeviceFrameView& source, float opacity,
                    raster::AssistDeviceResult result, cudaStream_t stream) {
  const auto pitch = std::size_t{source.width} * 4;
  const auto bytes = pitch * source.height;
  if (result.heatmap_rgba) {
    gpu::ensure_cuda_ok(
        cudaMemcpyAsync(plane.rgba, result.heatmap_rgba, bytes, cudaMemcpyDeviceToDevice, stream),
        "retain Live assist heatmap");
    return;
  }
  gpu::ensure_cuda_ok(cudaMemsetAsync(plane.rgba, 0, bytes, stream),
                      "clear Live selection preview");
  const raster::MaskRgbaWork mask{
    .overlay = {plane.rgba, pitch, static_cast<int>(source.width), static_cast<int>(source.height)},
    .mask = result.selection,
    .color = {255, 255, 255, static_cast<std::uint8_t>(std::lround(opacity * 255))},
    .stream = {stream}};
  gpu::ensure_cuda_ok(static_cast<cudaError_t>(raster::raster_mask_rgba(mask)),
                      "retain Live selection preview");
}

/// Groups the applicable layer bits with the raster preview request.
struct PreviewGroup {
  /// Selects enabled criteria participating in this preview.
  std::uint16_t bits{};
  /// Specifies the output mode and any selected layer within the compact group.
  raster::AssistPreview show;
};

/// Resolve combined previews even without matching detections, skipping disabled or empty
/// individual layers and rejecting unavailable selections or stale geometry.
std::optional<PreviewGroup> resolve_preview(const LiveAssistPreview& preview,
                                            const LiveCompiledPolicy& policy) {
  std::int32_t reference = -1;
  const auto& layers = policy.Policy().layers;
  std::optional<std::size_t> selected;
  if (preview.view != LiveAssistView::Combined) {
    selected = live_layer_position(layers, preview.layer);
    if (!selected)
      throw std::invalid_argument("Requested Live preview layer is unavailable");
    const auto& layer = layers[*selected];
    if (!layer.enabled)
      return {};
    if (layer.binding && !layer.binding->matches(policy.binding))
      throw std::invalid_argument("Live preview region belongs to a different capture mapping");
    if (layer.target) {
      const auto target = policy.ResolveTarget(*layer.target);
      if (!target)
        throw std::invalid_argument("Requested Live preview class is unavailable");
      reference = *target;
    }
  }
  const bool black_white = preview.view == LiveAssistView::EdgesBlackWhite;
  const bool edges = preview.view == LiveAssistView::Edges || black_white;
  PreviewGroup group{policy.Class(reference).layers,
                     {.opacity = preview.opacity,
                      .heatmap = !edges,
                      .selection = edges,
                      .monochrome = preview.view == LiveAssistView::Selection,
                      .edges = edges,
                      .black_white = black_white,
                      .suppression = preview.view == LiveAssistView::Suppression}};
  if (!selected) {
    // The combined overlay includes class-targeted layers even when that class
    // currently has no detections. Refinement keeps its per-class grouping.
    for (std::size_t i = 0; i < layers.size(); ++i) {
      const auto& layer = layers[i];
      if (layer.enabled && layer.recipe.has_criteria() &&
          (!layer.binding || layer.binding->matches(policy.binding)))
        group.bits |= std::uint16_t{1} << i;
    }
  } else {
    const auto bit = 1U << *selected;
    // An empty recipe has no pixels to preview yet. It remains editable.
    if (!(group.bits & bit))
      return {};
    group.show.layer = static_cast<std::size_t>(std::popcount(group.bits & (bit - 1U)));
  }
  return group;
}

/// Report optional assist refusal only after waiting for safe reuse and propagate physical, context
/// and settlement failures.
bool try_assist(const std::unique_ptr<raster::ImageAssistWorkspace>& workspace,
                std::string& refusal, auto&& operation) {
  try {
    operation();
    return true;
  } catch (const gpu::ImageStreamExecutionFailure&) {
    throw;
  } catch (const gpu::CudaContextFailure&) {
    throw;
  } catch (const gpu::CudaError& error) {
    if (error.shared_failure())
      throw;
    if (refusal.empty())
      refusal = error.what();
  } catch (const std::exception& error) {
    if (refusal.empty())
      refusal = error.what();
  }
  if (workspace)
    workspace->Wait();
  return false;
}
}  // namespace

std::size_t LiveDecisionWorker::AssistBytes(bool active_only) const noexcept {
  const auto sum = [active_only](const auto& pool) {
    std::size_t bytes{};
    for (const auto& slot : pool)
      if (!active_only || slot.use_count() > 1)
        bytes += slot->capacity;
    return bytes;
  };
  return sum(previews_) + sum(refinements_);
}

void LiveDecisionWorker::TrimAssist(bool retire) noexcept {
  // Retiring a playback epoch also retires the pool's references to its
  // readers. Their own leases remain valid until physical completion.
  const auto unused = [retire](const auto& slot) {
    return retire || slot.use_count() == 1;
  };
  std::erase_if(previews_, unused);
  std::erase_if(refinements_, unused);
}

template <class T>
std::shared_ptr<T> LiveDecisionWorker::ReserveAssist(std::vector<std::shared_ptr<T>>& pool,
                                                     std::size_t bytes, LiveFramePacer* playback) {
  // The ordinary decision always has priority over optional playback. A slot
  // released by history may itself provide the requested capacity.
  const auto idle = [](const auto& slot) {
    return slot.use_count() == 1;
  };
  const auto fit = [&] {
    return std::ranges::find_if(
        pool, [&](const auto& slot) { return idle(slot) && slot->capacity >= bytes; });
  };
  auto next = std::ranges::find_if(pool, idle);
  if (playback && (next == pool.end() || (*next)->capacity < bytes)) {
    if (const auto found = fit(); found != pool.end())
      return *found;
    const auto growth = bytes - (next == pool.end() ? 0 : (*next)->capacity);
    if (playback->YieldForAssist(AssistBytes() + growth)) {
      if (const auto released = fit(); released != pool.end())
        return *released;
      TrimAssist();
      next = pool.end();
    }
  }
  if (next == pool.end())
    next = pool.insert(next, std::make_shared<T>(device_, release_));
  auto& slot = **next;
  if (bytes > slot.capacity) {
    const auto receipt = slot.storage.handles().allocation.ReplaceDeviceBytes(slot.capacity, bytes);
    if (playback && receipt.allocation_failed() && receipt.failure == cudaErrorMemoryAllocation) {
      static_cast<void>(cudaGetLastError());
      playback->Pressure(true);
      if (const auto released = fit(); released != pool.end())
        return *released;
      TrimAssist();
      return ReserveAssist(pool, bytes, nullptr);
    }
    gpu::ensure_cuda_ok(receipt.failure, receipt.allocation_failed()
                                             ? "allocate Live assist storage"
                                             : "install Live assist storage");
  }
  return *next;
}

void LiveDecisionWorker::Evaluate(LiveAnalyzedInput& input,
                                  std::shared_ptr<const LivePolicyRead> policy,
                                  std::stop_token stop, LiveViewRequest request,
                                  const LiveFrameDecisions* rendered, LiveFramePacer* playback) {
  const bool trace = common::logging::enabled(spdlog::level::trace);
  const auto stamp = [trace] {
    return trace ? common::system::steady_clock_now_ns() : 0;
  };
  const auto started = stamp();
  const auto& preview = request.preview;
  const auto& catalog = input.completion->catalog();
  const auto regions = input.completion->candidates()->regions();
  const auto& source = *input.source();
  const auto& geometry = source.capture;
  const auto binding = spatial_binding(geometry);
  auto compiled = input.origin()->policies->Resolve(policy, catalog, binding);
  const auto policy_ready = stamp();
  const bool occlusion = compiled->MasksStacked();
  auto decision = std::make_shared<LiveFrameDecisions>(LiveFrameDecisions{
    source.frame, input.generation(), compiled, input.completion->candidates()});
  decision->request = std::move(policy);
  decision->view = request;
  const auto& crop_rules = compiled->Policy().crops;
  decision->background.assign_range(compiled->Clip());
  for (std::size_t i = 0; i < std::min(crop_rules.size(), regions.size()); ++i) {
    const auto& r = regions[i].source_region;
    if (crop_rules[i].background)
      decision->background.push_back({r.x, r.y, r.width, r.height});
  }
  std::array<bool, ml::runtime::kMaximumAnalysisRegions> negative_crops{};
  std::size_t candidate_count{};
  for (const auto& region : regions)
    candidate_count += region.count;
  decision->candidates.reserve(candidate_count);
  input.preview.reset();
  // Class and crop admission precedes refinement and mask creation. A rejected
  // proposal cannot replace a layer-built mask merely by overlapping its region.
  // Assist evidence describes edits; it never changes this model confidence.
  for (std::size_t r = 0; r < regions.size(); ++r) {
    const auto& region = regions[r];
    for (std::size_t i = 0; i < region.count; ++i) {
      auto d =
          compiled->Decide(region.class_references[i], region.SourceProposal(i, geometry.sampled),
                           region.confidences[i], std::nullopt);
      d.region = static_cast<std::uint32_t>(r);
      d.candidate = static_cast<std::uint32_t>(i);
      if (!region.accepts(i)) {
        // Retain the ordinal for indexed GPU planes, but admit no decision
        // for an excluded class, even if a background rule applies.
        d.allowed = d.display = d.training = d.collect = d.background = false;
      } else if (!crop_rules.empty()) {
        const auto rule = r < crop_rules.size() ? crop_rules[r] : LiveCropRule{};
        if (rule.background) {
          d.background = true;
          d.display = d.training = false;
        }
        const auto visible = region.Instance(i).box;
        const bool detected =
            std::ranges::all_of(visible, [](float v) { return std::isfinite(v); }) &&
            visible[2] > visible[0] && visible[3] > visible[1];
        d.collect = rule.background && rule.save_false_positives && detected &&
                    std::isfinite(d.raw) && std::max(d.raw, d.adjusted) >= d.threshold;
        negative_crops[r] |= d.collect;
      }
      decision->candidates.push_back(d);
    }
  }
  // Layer scopes use admitted boxes, independent of overlay visibility.
  for (std::size_t n = 0; n < compiled->Policy().layers.size(); ++n)
    compiled->DetectionDomain(n, regions, detection_domains_[n]);
  const auto admitted = stamp();
  std::shared_ptr<LiveRefinedMasks> refined;
  if (!try_assist(workspace_, decision->assist_failure, [&] {
        targets_.assign(candidate_count, {});
        std::size_t bytes{};
        for (std::size_t i = 0; i < decision->candidates.size(); ++i) {
          const auto& d = decision->candidates[i];
          const auto& region = regions[d.region];
          if (!region.accepts(d.candidate))
            continue;
          const auto& meaning = compiled->Class(region.class_references[d.candidate]);
          // Rejected proposals never become training annotations. Keep their model
          // facts, but reserve full-resolution mask storage only above the threshold.
          if (!std::isfinite(region.confidences[d.candidate]) ||
              region.confidences[d.candidate] < meaning.threshold)
            continue;
          const auto instance = compiled->Instance(region, d.candidate);
          auto box = region.Instance(d.candidate).box;
          if (!std::ranges::all_of(box, [](float v) { return std::isfinite(v); }) ||
              box[2] <= box[0] || box[3] <= box[1])
            continue;
          const auto original = box;
          bool active = !instance.clip_regions.empty() ||
                        (occlusion && region.masks_available &&
                         region.confidences[d.candidate] >= meaning.threshold);
          unsigned margin{};
          for (std::size_t n = 0; n < compiled->Policy().layers.size(); ++n) {
            const auto& l = compiled->Policy().layers[n];
            if (!(meaning.layers & (1U << n)) ||
                l.mask_effect() == imaging::AssistMaskOperation::None)
              continue;
            active = true;
            if (l.touching_mask_only && l.mask_effect() == imaging::AssistMaskOperation::Add &&
                !l.detection_domain && (!l.domain || l.outside_domain)) {
              // A connected island may extend beyond the original box. Reserve its
              // admitted crop once; component filtering decides which pixels survive.
              const auto& scope = region.source_region;
              box = {float(scope.x), float(scope.y), float(scope.x + scope.width),
                     float(scope.y + scope.height)};
            }
            if (!l.detection_domain && l.recipe.morphology != imaging::AssistMorphology::None)
              margin += l.recipe.radius;
            if (l.recipe.smooth_mask)
              margin += l.recipe.contour_radius;
            if (l.recipe.hint.enabled)
              margin += l.recipe.hint.growth;
            if (l.domain && !l.outside_domain && !l.detection_domain &&
                (l.mask_effect() == imaging::AssistMaskOperation::Add ||
                 l.mask_effect() == imaging::AssistMaskOperation::Replace)) {
              const auto a = *l.sampled_domain(binding);
              const std::array scope{float(a.x), float(a.y), float(a.x + a.width),
                                     float(a.y + a.height)};
              if (original[0] < scope[2] && original[1] < scope[3] && original[2] > scope[0] &&
                  original[3] > scope[1]) {
                box[0] = std::min(box[0], scope[0]);
                box[1] = std::min(box[1], scope[1]);
                box[2] = std::max(box[2], scope[2]);
                box[3] = std::max(box[3], scope[3]);
              }
            }
          }
          if (!active)
            continue;
          const auto& r = region.source_region;
          const auto lower = [margin](float v, unsigned first, unsigned last) {
            return static_cast<unsigned>(
                std::clamp(std::floor(v) - float(margin), float(first), float(last)));
          };
          const auto upper = [margin](float v, unsigned first, unsigned last) {
            return static_cast<unsigned>(
                std::clamp(std::ceil(v) + float(margin), float(first), float(last)));
          };
          const auto x = lower(box[0], r.x, r.x + r.width), y = lower(box[1], r.y, r.y + r.height),
                     right = upper(box[2], r.x, r.x + r.width),
                     bottom = upper(box[3], r.y, r.y + r.height);
          if (right <= x || bottom <= y)
            continue;
          auto& target = targets_[i];
          target.area = {x, y, right - x, bottom - y};
          target.mask_bytes = std::size_t(right - x) * (bottom - y);
          bytes = common::math::checked_add(bytes, target.mask_bytes,
                                            "Live refined masks exceed addressable storage");
        }
        if (catalog.catalog && catalog.domain == data::catalog::ClassReferenceDomain::Foreground) {
          for (const auto& layer : compiled->Policy().layers) {
            if (!layer.enabled || !layer.create_mask || !layer.target || !layer.domain ||
                !layer.recipe.has_criteria() || (layer.binding && !layer.binding->matches(binding)))
              continue;
            if (layer.mask_effect() != imaging::AssistMaskOperation::Add &&
                layer.mask_effect() != imaging::AssistMaskOperation::Replace)
              continue;
            const auto category = compiled->ResolveTarget(*layer.target);
            if (!category)
              continue;
            const auto area = *layer.sampled_domain(binding);
            bool has_base = std::ranges::any_of(decision->authored, [&](const auto& base) {
              return base.class_reference == *category && base.mask.area == area;
            });
            if (!has_base)
              has_base = std::ranges::any_of(decision->candidates, [&](const auto& d) {
                if (!d.display || d.class_reference != *category)
                  return false;
                const auto box = compiled->Instance(regions[d.region], d.candidate).box;
                if (box[2] <= box[0] || box[3] <= box[1])
                  return false;
                if (!layer.allow_cutoff && !layer.outside_domain)
                  return area.contains(box);
                return box[0] < float(area.x + area.width) &&
                       box[1] < float(area.y + area.height) && box[2] > float(area.x) &&
                       box[3] > float(area.y);
              });
            if (has_base)
              continue;
            raster::AssistRefinement target{.mask_bytes = std::size_t(area.width) * area.height,
                                            .area = area};
            targets_.push_back(target);
            bytes = common::math::checked_add(bytes, target.mask_bytes,
                                              "Live authored masks exceed addressable storage");
            decision->authored.push_back({layer.id, *category, target});
          }
        }
        if (!bytes)
          return;
        // Each retained slot has a bounded allocation of compact detection ROIs.
        if (bytes > (128U << 20))
          throw std::length_error("Live mask refinement exceeds device byte budget");
        refined = ReserveAssist(refinements_, bytes, playback);
        auto* pixels = static_cast<std::uint8_t*>(refined->storage.handles().allocation.active());
        for (auto& target : targets_)
          if (target.mask_bytes) {
            target.mask = pixels;
            pixels += target.mask_bytes;
          }
        refined->targets = targets_;
      })) {
    refined.reset();
    decision->authored.clear();
  }
  std::string preview_failure;
  std::optional<PreviewGroup> preview_group;
  if (preview.view != LiveAssistView::Off)
    try_assist(workspace_, preview_failure,
               [&] { preview_group = resolve_preview(preview, *compiled); });
  grouped_.clear();
  std::optional<raster::AssistFrame> frame;
  try_assist(workspace_, decision->assist_failure, [&] {
    bool ordered = true;
    for (std::size_t ordinal = 0; ordinal < decision->candidates.size(); ++ordinal) {
      const auto& d = decision->candidates[ordinal];
      if (!regions[d.region].accepts(d.candidate))
        continue;
      const auto bits = compiled->Class(d.class_reference).layers;
      if (!bits && !(refined && refined->targets[ordinal].mask))
        continue;
      if (grouped_.empty())
        grouped_.reserve(candidate_count);
      else if (grouped_.back().layers > bits)
        ordered = false;
      grouped_.push_back({ordinal, bits});
    }
    if (!ordered)
      std::ranges::sort(grouped_, {}, &GroupedCandidate::layers);
    if (!grouped_.empty() || preview_group || !decision->authored.empty()) {
      if (!workspace_)
        workspace_ = std::make_unique<raster::ImageAssistWorkspace>(
            gpu::DeviceContext(device_, gpu::cuda_image_copy_backend(),
                               gpu::DeviceContextMode::PrimaryInterop, -1, execution_));
      frame = workspace_->Bind(input.completion->image());
    }
  });
  const auto prepared = stamp();
  if (frame) {
    const auto prepare_layers = [&](std::uint16_t bits,
                                    std::array<raster::AssistLayer, kLiveLayerCapacity>& storage,
                                    std::optional<LiveLayerId> authored = {}) {
      std::size_t count{};
      bool begun = !authored;
      for (std::size_t n = 0; n < compiled->Policy().layers.size(); ++n) {
        if (!(bits & (1U << n)))
          continue;
        const auto& layer = compiled->Policy().layers[n];
        const bool creating = authored && layer.id == *authored;
        begun |= creating;
        const auto domain = layer.sampled_domain(binding);
        auto& stored = storage[count++];
        const auto effect = layer.mask_effect();
        stored = {&layer.recipe, domain,
                  effect == imaging::AssistMaskOperation::Subtract ? -1.F : 1.F, layer.inverted,
                  layer.outside_domain};
        if (layer.detection_domain)
          stored.detections = detection_domains_[n];
        stored.mask_operation = effect;
        stored.contributes_evidence = false;
        stored.require_containment = !layer.allow_cutoff;
        stored.clip_to_domain = layer.allow_cutoff;
        stored.touching_mask_only = layer.touching_mask_only;
        stored.visible = !std::ranges::contains(preview.hidden, layer.id);
        if (authored && !begun)
          stored.recipe = nullptr;
      }
      return std::span{storage}.first(count);
    };
    const auto render_preview = [&](const auto& submit) {
      return try_assist(workspace_, preview_failure, [&] {
        auto plane =
            ReserveAssist(previews_, std::size_t{source.width} * source.height * 4, playback);
        plane->rgba = static_cast<std::uint8_t*>(plane->storage.handles().allocation.active());
        auto resources = std::pair{plane, input.annotations()};
        auto custody = raster::AssistLease::Allocation(
            std::make_shared<decltype(resources)>(std::move(resources)));
        submit(preview_group->show, std::move(custody),
               [plane, &source, opacity = preview.opacity](raster::AssistDeviceResult result,
                                                           std::uintptr_t stream) {
                 retain_preview(*plane, source, opacity, result,
                                reinterpret_cast<cudaStream_t>(stream));
               });
        input.preview = std::move(plane);
      });
    };
    const auto evaluate_group = [&](std::uint16_t bits, std::span<const GroupedCandidate> group) {
      if (stop.stop_requested())
        return;
      std::array<raster::AssistLayer, kLiveLayerCapacity> storage;
      const auto layers = prepare_layers(bits, storage);
      const bool displaying = preview_group && bits == preview_group->bits;
      const bool evidence_needed =
          std::ranges::any_of(layers, &raster::AssistLayer::contributes_evidence);
      if (!try_assist(workspace_, group.empty() ? preview_failure : decision->assist_failure, [&] {
            submitted_ordinals_.clear();
            instances_.clear();
            targets_.clear();
            for (const auto& member : group) {
              // Layers without score evidence only need candidates that own a real
              // refinement mask. Preserve the group outcome for every other decision.
              if (!evidence_needed && (!refined || !refined->targets[member.ordinal].mask))
                continue;
              const auto& d = decision->candidates[member.ordinal];
              submitted_ordinals_.push_back(member.ordinal);
              instances_.push_back(compiled->Instance(regions[d.region], d.candidate));
              if (refined)
                targets_.push_back(refined->targets[member.ordinal]);
            }
            evidence_.resize(instances_.size());
          })) {
        if (refined)
          for (const auto& member : group)
            refined->targets[member.ordinal] = {};
        return;
      }
      const auto submit = [&](raster::AssistPreview show, raster::AssistLease custody,
                              const raster::ImageAssistWorkspace::Consumer& consume = {}) {
        const auto resources = std::pair{std::move(custody), refined};
        if (!workspace_->Evaluate(
                *frame, layers, instances_, evidence_, show,
                {raster::AssistLease::Allocation(std::make_shared<decltype(resources)>(resources)),
                 0, nullptr, nullptr, targets_, !occlusion},
                consume, stop))
          throw std::invalid_argument("Live assist cancelled");
      };
      bool delivered = false;
      if (displaying)
        delivered = render_preview(submit);
      if (!delivered && !group.empty() && !stop.stop_requested())
        delivered = try_assist(workspace_, decision->assist_failure, [&] {
          submit({}, raster::AssistLease::Allocation(input.annotations()));
        });
      if (delivered) {
        if (!evidence_needed)
          for (const auto& member : group) {
            auto& d = decision->candidates[member.ordinal];
            d.evidence = 0;
            d.evidence_available = true;
          }
        for (std::size_t n = 0; n < submitted_ordinals_.size(); ++n) {
          const auto ordinal = submitted_ordinals_[n];
          auto& d = decision->candidates[ordinal];
          d.evidence = evidence_[n];
          d.evidence_available = std::isfinite(d.evidence);
          if (!d.evidence_available && decision->assist_failure.empty())
            decision->assist_failure = "Live assist returned invalid evidence";
          if (refined)
            refined->targets[ordinal] = targets_[n];
        }
      } else if (refined) {
        for (const auto& member : group)
          refined->targets[member.ordinal] = {};
      }
    };
    bool preview_group_seen = false;
    for (auto group : grouped_ | std::views::chunk_by([](const auto& a, const auto& b) {
                        return a.layers == b.layers;
                      })) {
      const auto bits = group.front().layers;
      evaluate_group(bits, group);
      preview_group_seen |= preview_group && preview_group->bits == bits;
    }
    if (preview_group && !preview_group_seen)
      evaluate_group(preview_group->bits, {});
    if (refined) {
      for (std::size_t i = 0; i < decision->authored.size(); ++i) {
        auto& authored = decision->authored[i];
        auto& target = refined->targets[candidate_count + i];
        std::array<raster::AssistLayer, kLiveLayerCapacity> storage;
        const auto bits = compiled->Class(authored.class_reference).layers;
        const auto layers = prepare_layers(bits, storage, authored.layer);
        const std::array<raster::AssistInstance, 1> empty{};
        std::array<float, 1> evidence{};
        const auto submit = [&](raster::AssistPreview show, raster::AssistLease custody,
                                const raster::ImageAssistWorkspace::Consumer& consume = {}) {
          const auto resources = std::pair{std::move(custody), refined};
          if (!workspace_->Evaluate(*frame, layers, empty, evidence, show,
                                    {.custody = raster::AssistLease::Allocation(
                                         std::make_shared<decltype(resources)>(resources)),
                                     .refinements = std::span{&target, 1},
                                     .fit_bounds = !occlusion},
                                    consume, stop))
            throw std::invalid_argument("Live mask creation cancelled");
        };
        // Mask-only previews need the result of earlier layers, including a mask
        // authored without an inference candidate.
        const auto selected_layer =
            preview_group && preview_group->bits == bits ? preview_group->show.layer : std::nullopt;
        const bool displaying =
            selected_layer && layers[*selected_layer].recipe &&
            (layers[*selected_layer].recipe->hint.enabled ||
             (!layers[*selected_layer].recipe->has_criteria() &&
              layers[*selected_layer].mask_operation != imaging::AssistMaskOperation::None));
        bool delivered = displaying && render_preview(submit);
        if (!delivered && !stop.stop_requested())
          delivered = try_assist(workspace_, decision->assist_failure,
                                 [&] { submit({}, raster::AssistLease::Allocation(refined)); });
        if (delivered)
          authored.mask = target;
      }
    }
  } else {
    refined.reset();
    decision->authored.clear();
  }
  const auto assisted_at = stamp();
  const bool cancelled = frame && stop.stop_requested();
  if (cancelled) {
    input.preview.reset();
    decision->authored.clear();
    decision->assist_failure = "Live assist cancelled";
  }
  for (auto& d : decision->candidates) {
    const bool assisted = compiled->Class(d.class_reference).layers != 0;
    if (!assisted || cancelled || !d.evidence_available) {
      d.evidence = 0;
      d.evidence_available = !assisted;
    }
  }
  if (occlusion && refined && frame && !cancelled) {
    if (!try_assist(workspace_, decision->assist_failure, [&] {
          occlusion_.clear();
          submitted_ordinals_.clear();
          for (std::size_t i = 0; i < decision->candidates.size(); ++i) {
            const auto& mask = refined->targets[i];
            if (!mask.mask)
              continue;
            const auto& d = decision->candidates[i];
            submitted_ordinals_.push_back(i);
            occlusion_.push_back({mask, compiled->Class(d.class_reference).mask_order, d.display});
          }
          for (std::size_t i = 0; i < decision->authored.size(); ++i) {
            const auto& a = decision->authored[i];
            const auto ordinal = candidate_count + i;
            if (!a.mask.mask) {
              refined->targets[ordinal] = a.mask;
              continue;
            }
            submitted_ordinals_.push_back(ordinal);
            occlusion_.push_back({a.mask, compiled->Class(a.class_reference).mask_order});
          }
          if (!workspace_->Occlude(*frame, occlusion_, raster::AssistLease::Allocation(refined),
                                   stop))
            throw std::invalid_argument("Live mask occlusion cancelled");
          for (std::size_t i = 0; i < occlusion_.size(); ++i)
            refined->targets[submitted_ordinals_[i]] = occlusion_[i].mask;
          for (std::size_t i = 0; i < decision->authored.size(); ++i)
            decision->authored[i].mask = refined->targets[candidate_count + i];
        })) {
      refined.reset();
      decision->authored.clear();
    }
  }
  if (refined && !cancelled)
    for (std::size_t i = 0; i < decision->candidates.size(); ++i) {
      const auto& target = refined->targets[i];
      if (!target.mask)
        continue;
      auto& d = decision->candidates[i];
      const auto b = target.bounds;
      if (b.valid())
        d.display_box =
            std::array{float(b.x), float(b.y), float(b.x + b.width), float(b.y + b.height)};
      else
        d.display = d.training = false;
    }
  if (frame)
    workspace_->ReleaseFrame(*frame);
  const auto refined_at = stamp();
  // A preview refusal may hide only the diagnostic overlay. A failed mask edit
  // leaves model facts available, but must never publish a partly edited frame.
  decision->refinement_complete = !cancelled && decision->assist_failure.empty();
  if (decision->assist_failure.empty())
    decision->assist_failure = std::move(preview_failure);
  for (std::size_t i = 0; i < regions.size(); ++i)
    if (negative_crops[i])
      decision->negative_crops.push_back(static_cast<std::uint16_t>(i));
  decision->preview_applied = static_cast<bool>(input.preview);
  if (!cancelled)
    decision->refined = std::move(refined);
  Stitch(*decision, regions, {source.width, source.height});
  LimitDetections(*decision);
  const auto tracking_start = stamp();
  tracker_.Update(*input.completion, input.display.tracking, *decision, rendered);
  const auto tracking_end = stamp();
  // Tracking still owns identity, but its temporal warp cannot move a clipped
  // silhouette back across a hard region boundary (or fill gaps in a region union).
  for (const auto& group : decision->groups)
    if (decision->Clipped(group))
      decision->candidates[group.representative].display_box = group.box;
  input.decisions = std::move(decision);
  if (trace) {
    const auto finished = stamp();
    common::logging::observe("live", spdlog::level::trace, [&](auto& log) {
      const auto& arrival = input.completion->arrival();
      const auto& evaluated = *input.decisions;
      if (input.completion->provenance()) {
        std::size_t ordinal{};
        for (std::size_t i = 0; i < regions.size(); ++i) {
          const auto& region = regions[i];
          const auto members = std::span(evaluated.candidates).subspan(ordinal, region.count);
          log.trace(
              R"({{"event":"live.crop.evaluated","session":{},"frame":{},"ordinal":{},"generation":{},"crop":{},"slot":{},"width":{},"height":{},"candidates":{},"visible":{},"masks":{},"complete":{}}})",
              source.frame.session, source.frame.sequence, arrival.ordinal, input.generation(), i,
              region.model_slot, region.source_region.width, region.source_region.height,
              region.count, std::ranges::count(members, true, &LiveDecision::display),
              region.masks_available, input.completion->complete());
          ordinal += region.count;
        }
      }
      log.trace(
          R"({{"event":"live.tracking.evaluated","session":{},"ordinal":{},"tracking":{},"smoothing":{},"history_frames":{},"candidates":{},"groups":{},"elapsed_ns":{}}})",
          arrival.session, arrival.ordinal, input.display.tracking.enabled,
          input.display.tracking.smooth_boxes, input.display.tracking.history_frames,
          evaluated.candidates.size(), evaluated.groups.size(), tracking_end - tracking_start);
      log.trace(
          R"({{"event":"live.decision.evaluated","session":{},"frame":{},"ordinal":{},"model":{},"policy":{},"candidates":{},"groups":{},"authored":{},"cancelled":{},"refinement_complete":{},"policy_ns":{},"admission_ns":{},"assist_prepare_ns":{},"assist_ns":{},"refinement_ns":{},"stitch_ns":{},"tracking_ns":{},"finalize_ns":{},"elapsed_ns":{},"started_ns":{},"ended_ns":{}}})",
          source.frame.session, source.frame.sequence, arrival.ordinal, input.generation(),
          evaluated.policy->revision, evaluated.candidates.size(), evaluated.groups.size(),
          evaluated.authored.size(), cancelled, evaluated.refinement_complete,
          policy_ready - started, admitted - policy_ready, prepared - admitted,
          assisted_at - prepared, refined_at - assisted_at, tracking_start - refined_at,
          tracking_end - tracking_start, finished - tracking_end, finished - started, started,
          finished);
    });
  }
}

void LiveDecisionWorker::LimitDetections(LiveFrameDecisions& decisions) {
  // Reuse stitching scratch. Rank only capped visible representatives; original
  // candidates and training labels remain intact, including merged mask members.
  spatial_.clear();
  for (std::size_t i = 0; i < decisions.candidates.size(); ++i) {
    const auto& d = decisions.candidates[i];
    if (d.display && decisions.policy->Class(d.class_reference).maximum_detections)
      spatial_.push_back(i);
  }
  std::ranges::sort(spatial_, [&](auto a, auto b) {
    const auto& x = decisions.candidates[a];
    const auto& y = decisions.candidates[b];
    if (x.class_reference != y.class_reference)
      return x.class_reference < y.class_reference;
    return x.adjusted == y.adjusted ? a < b : x.adjusted > y.adjusted;
  });
  std::optional<std::int32_t> category;
  std::uint32_t count{};
  for (const auto i : spatial_) {
    auto& d = decisions.candidates[i];
    if (category != d.class_reference) {
      category = d.class_reference;
      count = 0;
    }
    if (++count > decisions.policy->Class(d.class_reference).maximum_detections)
      d.display = false;
  }
}

void LiveDecisionWorker::Stitch(LiveFrameDecisions& decisions,
                                std::span<const LiveAnalysisRegion> regions,
                                imaging::VisualExtent extent) {
  stitching_.clear();
  stitching_.reserve(decisions.candidates.size());
  for (std::size_t i = 0; i < decisions.candidates.size(); ++i) {
    const auto& d = decisions.candidates[i];
    if (!d.training && !d.collect && d.adjusted < .1F)
      continue;
    const auto& region = regions[d.region];
    if (!region.accepts(d.candidate))
      continue;
    if (decisions.refined && decisions.refined->targets[i].mask &&
        !decisions.refined->targets[i].bounds.valid())
      continue;
    const auto box = d.display_box.value_or(region.Instance(d.candidate).box);
    const auto& r = region.source_region;
    const bool clipped =
        (r.x > 0 && box[0] <= static_cast<float>(r.x) + 1) ||
        (r.y > 0 && box[1] <= static_cast<float>(r.y) + 1) ||
        (r.x + r.width < extent.width && box[2] >= static_cast<float>(r.x + r.width) - 1) ||
        (r.y + r.height < extent.height && box[3] >= static_cast<float>(r.y + r.height) - 1);
    if (std::ranges::all_of(box, [](float v) { return std::isfinite(v); }) && box[2] > box[0] &&
        box[3] > box[1])
      stitching_.push_back({static_cast<std::uint32_t>(i), box, clipped});
  }
  const auto intersection = [](const auto& a, const auto& b) {
    return std::array<float, 4>{std::max(a[0], b[0]), std::max(a[1], b[1]), std::min(a[2], b[2]),
                                std::min(a[3], b[3])};
  };
  const auto area = [](const auto& box) {
    return std::max(0.F, box[2] - box[0]) * std::max(0.F, box[3] - box[1]);
  };
  const auto matches = [&](const auto& a, const auto& b, float threshold, bool fragment) {
    const auto overlap = area(intersection(a, b)), aa = area(a), ba = area(b);
    return overlap > threshold * (aa + ba - overlap) ||
           (fragment && overlap > .5F * std::min(aa, ba));
  };
  const auto crop_box = [](const auto& region) {
    return std::array<float, 4>{float(region.x), float(region.y), float(region.x + region.width),
                                float(region.y + region.height)};
  };
  const auto seam_matches = [&](const StitchCandidate& a, const StitchCandidate& b) {
    if (!a.clipped || !b.clipped)
      return false;
    const auto ar = crop_box(regions[decisions.candidates[a.ordinal].region].source_region);
    const auto br = crop_box(regions[decisions.candidates[b.ordinal].region].source_region);
    const auto shared = intersection(ar, br);
    if (!area(shared))
      return false;
    // Both observations must continue through facing crop boundaries. Merely
    // intersecting an overlap strip does not identify two neighboring objects.
    bool crossing{};
    for (std::size_t axis = 0; axis < 2; ++axis) {
      const auto end = axis + 2;
      const bool forward = ar[axis] < br[axis];
      const auto& left = forward ? a.box : b.box;
      const auto& right = forward ? b.box : a.box;
      const auto& lc = forward ? ar : br;
      const auto& rc = forward ? br : ar;
      crossing |= lc[axis] < rc[axis] && lc[end] < rc[end] && left[end] >= lc[end] - 1 &&
                  right[axis] <= rc[axis] + 1 && left[axis] < rc[axis] && right[end] > lc[end];
    }
    return crossing &&
           matches(intersection(a.box, shared), intersection(b.box, shared), .5F, false);
  };
  // Connected non-maximum merging retains every mask piece, including multiple
  // observations from one crop. Weighted union and path compression need only
  // linear reusable scratch, without a dense pair matrix or per-group heaps.
  merged_.clear();
  merged_.reserve(stitching_.size());
  for (std::size_t i = 0; i < stitching_.size(); ++i)
    merged_.push_back({stitching_[i].ordinal, stitching_[i].box, i, 1});
  const auto root = [&](std::size_t i) {
    while (merged_[i].parent != i) {
      merged_[i].parent = merged_[merged_[i].parent].parent;
      i = merged_[i].parent;
    }
    return i;
  };
  const auto join = [&](std::size_t i, std::size_t j) {
    i = root(i);
    j = root(j);
    if (i == j)
      return;
    if (merged_[i].count < merged_[j].count)
      std::swap(i, j);
    auto& a = merged_[i];
    auto& b = merged_[j];
    b.parent = i;
    a.count += b.count;
    const auto score = [&](std::uint32_t ordinal) {
      return decisions.candidates[ordinal].adjusted;
    };
    if (score(b.representative) > score(a.representative) ||
        (score(b.representative) == score(a.representative) && b.representative < a.representative))
      a.representative = b.representative;
    for (std::size_t axis = 0; axis < 2; ++axis) {
      a.box[axis] = std::min(a.box[axis], b.box[axis]);
      a.box[axis + 2] = std::max(a.box[axis + 2], b.box[axis + 2]);
    }
  };
  spatial_.resize(stitching_.size());
  std::iota(spatial_.begin(), spatial_.end(), std::size_t{});
  const auto category = [&](std::size_t index) {
    return decisions.candidates[stitching_[index].ordinal].class_reference;
  };
  // Rebuild the same interval index for raw observations and completed crop
  // groups. Comparisons use frozen boxes; growing union bounds cannot create
  // artificial overlap edges while traversing a connected component.
  const auto connect = [&](auto&& accepts) {
    std::ranges::sort(spatial_, [&](auto a, auto b) {
      if (category(a) != category(b))
        return category(a) < category(b);
      return stitching_[a].box[0] < stitching_[b].box[0];
    });
    right_.resize(spatial_.size());
    for (std::size_t i = 0; i < spatial_.size(); ++i)
      right_[i] = i && category(spatial_[i]) == category(spatial_[i - 1])
                      ? std::max(right_[i - 1], stitching_[spatial_[i]].box[2])
                      : stitching_[spatial_[i]].box[2];
    for (const auto i : spatial_) {
      const auto& a = stitching_[i];
      const auto& da = decisions.candidates[a.ordinal];
      const auto first = std::ranges::lower_bound(spatial_, da.class_reference, {}, category);
      const auto last =
          std::ranges::upper_bound(first, spatial_.end(), da.class_reference, {}, category);
      const auto begin = static_cast<std::size_t>(first - spatial_.begin()),
                 end = static_cast<std::size_t>(last - spatial_.begin());
      const auto lower =
          std::upper_bound(right_.begin() + static_cast<std::ptrdiff_t>(begin),
                           right_.begin() + static_cast<std::ptrdiff_t>(end), a.box[0]);
      for (auto k = static_cast<std::size_t>(lower - right_.begin()); k < end; ++k) {
        const auto j = spatial_[k];
        const auto& b = stitching_[j];
        if (b.box[0] >= a.box[2])
          break;
        if (j <= i || root(i) == root(j))
          continue;
        const auto& db = decisions.candidates[b.ordinal];
        if (da.background != db.background || da.allowed != db.allowed || da.display != db.display)
          continue;
        if (accepts(a, b))
          join(i, j);
      }
    }
  };
  connect([&](const StitchCandidate& a, const StitchCandidate& b) {
    const bool different_crop =
        decisions.candidates[a.ordinal].region != decisions.candidates[b.ordinal].region;
    return matches(a.box, b.box, different_crop ? .5F : .65F,
                   different_crop && (a.clipped || b.clipped)) ||
           (different_crop && seam_matches(a, b));
  });
  std::erase_if(spatial_, [&](auto i) { return root(i) != i; });
  for (const auto i : spatial_)
    stitching_[i].box = merged_[i].box;
  // Final class-aware NMM also catches small detections nested inside a main
  // detection: ordinary IoU is tiny there. IoS > .8 requires near containment.
  // Keep union geometry and the strongest confidence, rather than discarding
  // mask support as hard NMS would. See SAHI's connected NMM / IoS approach.
  connect([&](const StitchCandidate& a, const StitchCandidate& b) {
    const auto overlap = area(intersection(a.box, b.box));
    return matches(a.box, b.box, .5F, false) || overlap > .8F * std::min(area(a.box), area(b.box));
  });
  decisions.groups.clear();
  decisions.groups.reserve(spatial_.size());
  decisions.group_members.resize(stitching_.size());
  std::uint32_t begin{};
  for (std::size_t i = 0; i < merged_.size(); ++i) {
    auto& group = merged_[i];
    if (group.parent != i)
      continue;
    const auto count = static_cast<std::uint32_t>(group.count);
    decisions.groups.push_back({group.representative, group.box, begin, count});
    if (count > 1)
      decisions.candidates[group.representative].display_box = group.box;
    group.count = begin;  // Reuse the settled count as the flat membership cursor.
    begin += count;
  }
  for (std::size_t i = 0; i < stitching_.size(); ++i) {
    auto& group = merged_[root(i)];
    const auto ordinal = stitching_[i].ordinal;
    decisions.group_members[group.count++] = ordinal;
  }
  // Confidence, labels, tracking and limits always use the strongest proposal.
  // Retain an admitted mask separately if the winner is a box-only model.
  for (const auto& group : decisions.groups) {
    if (group.member_count < 2)
      continue;
    const auto best = group.representative;
    const auto& representative = decisions.candidates[best];
    const auto& region = regions[representative.region];
    auto geometry = best;
    std::array<std::uint32_t, ml::runtime::kMaximumAnalysisRegions> local;
    local.fill(UINT32_MAX);
    const bool needs_mask =
        representative.training && !region.masks_available && !decisions.Refinement(best);
    for (const auto ordinal : decisions.Members(group)) {
      if (ordinal == best)
        continue;
      auto& duplicate = decisions.candidates[ordinal];
      const auto& other = regions[duplicate.region];
      if (duplicate.region != representative.region) {
        auto& winner = local[duplicate.region];
        if (winner == UINT32_MAX || duplicate.adjusted > decisions.candidates[winner].adjusted)
          winner = ordinal;
      }
      if (needs_mask && duplicate.training && other.model_slot != region.model_slot &&
          (other.masks_available || decisions.Refinement(ordinal)) &&
          (geometry == best || duplicate.adjusted > decisions.candidates[geometry].adjusted))
        geometry = ordinal;
    }
    for (const auto ordinal : decisions.Members(group)) {
      if (ordinal == best)
        continue;
      auto& duplicate = decisions.candidates[ordinal];
      if (local[duplicate.region] == ordinal) {
        if (decisions.crop_winners.empty())
          decisions.crop_winners.resize(decisions.candidates.size());
        decisions.crop_winners[ordinal] = {true, duplicate.training, duplicate.collect};
      }
      duplicate.duplicate = true;
      duplicate.display = duplicate.training = duplicate.collect = false;
    }
    if (geometry != best) {
      if (decisions.geometry_owner.empty()) {
        decisions.geometry_owner.resize(decisions.candidates.size());
        std::iota(decisions.geometry_owner.begin(), decisions.geometry_owner.end(), 0U);
      }
      decisions.geometry_owner[best] = UINT32_MAX;
      decisions.geometry_owner[geometry] = best;
    }
  }
}
}  // namespace mmltk::backend::media::live
