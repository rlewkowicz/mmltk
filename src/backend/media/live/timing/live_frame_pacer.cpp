#include "live_frame_pacer.h"
#include "analysis/analysis_copy_batch.h"
#include "gpu/live_device_types.h"
#include "analysis/live_analysis_product.h"
#include "live_decision.h"
#include "backend/ml/runtime/analysis_storage.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <inplace_vector>
#include <meta>
#include <new>
#include <utility>

namespace mmltk::backend::media::live {
/// Use the inference runtime's initialized annotation plane definitions for playback copies.
namespace runtime = ml::runtime;

namespace {
/// Round a byte count up to the next eight-byte boundary for packed storage.
constexpr std::size_t aligned(std::size_t n) noexcept {
  return (n + 7) & ~std::size_t{7};
}

/// Require a displayed associated group with at least one enabled and available visual feature.
bool visible(const LiveAnalyzedInput& input, const LiveDetectionGroup& group) {
  const auto& decision = input.decisions->candidates[group.representative];
  if (!group.association || !decision.display)
    return false;
  if (input.display.boxes || input.display.labels)
    return true;
  const auto regions = input.completion->candidates()->regions();
  const auto& region = regions[decision.region];
  if ((input.display.skeletons || input.display.uncertainty) && region.keypoints_available &&
      region.keypoint_counts[decision.candidate] > 0)
    return true;
  if (!input.display.masks || !input.display.mask_alpha())
    return false;
  return std::ranges::any_of(input.decisions->Members(group), [&](auto ordinal) {
    const auto& member = input.decisions->candidates[ordinal];
    return regions[member.region].masks_available || input.decisions->Refinement(ordinal);
  });
}
}  // namespace

bool LivePlaybackClock::advance(capture::SourceArrival arrival, std::uint32_t requested,
                                std::uint32_t capacity) noexcept {
  if (!arrival.session || !arrival.ordinal)
    return false;
  if (previous_.session == arrival.session && previous_.ordinal >= arrival.ordinal)
    return false;
  const auto target = std::min({requested, capacity, kLiveTrackingHistory});
  if (previous_.session != arrival.session) {
    intervals_ = depth_ = 0;
  } else if (depth_ == target) {
    intervals_ = 0;
  } else if (++intervals_ == kRampIntervals) {
    intervals_ = 0;
    if (depth_ < target)
      ++depth_;
    else
      --depth_;
  }
  previous_ = {arrival.session, arrival.ordinal};
  return true;
}

/// Own a detached playback copy until candidate views and escaped device readers have both retired.
struct LiveFramePacer::Slot {
  /// Retain the copied bytes and completion event under the origin's CUDA release authority.
  LiveRetainedCudaStorage storage;
  /// Account for allocated device bytes including reusable surplus.
  std::size_t capacity{};
  /// Describe the tightly packed copied frame independently of the producer's slot.
  DeviceFrameView image;
  /// Preserve initialized annotation prefixes with addresses rebased into this slot.
  std::vector<runtime::AnalysisAnnotationStorage> annotations;
  /// Hold compact candidate views backed by the detached annotations.
  LiveCandidateProduct candidates;
  /// Publish availability only after every reader has released its share.
  std::atomic_bool idle{true};

  /// Bind storage lifetime to the original analysis device and release reporter.
  explicit Slot(const LiveAnalysisOrigin& origin) : storage(origin.device, origin.release) {}

  /// Share one reuse barrier across candidate readers and independent pixel or mask readers. The
  /// last reader returns the slot and publishes the reset views to the next decision-thread
  /// acquisition.
  struct Lease {
    /// Keep the playback slot alive until its final detached reference disappears.
    std::shared_ptr<Slot> owner;

    /// Publish the reset views for reuse when the last lease owner exits.
    ~Lease() { owner->idle.store(true, std::memory_order_release); }
  };

  /// Tie cleanup of candidate views to the last candidate reader.
  struct Read {
    /// Hold the reuse barrier during reset even if other device views remain live.
    std::shared_ptr<Lease> lease;

    /// Clear mutable candidate views before releasing this reader's lease.
    ~Read() { lease->owner->candidates.Reset(); }
  };

  /// Acquire the final reader's release before allowing another copy into the slot.
  [[nodiscard]] bool available() const noexcept { return idle.load(std::memory_order_acquire); }
};

void LiveFramePacer::TrimIdle() noexcept {
  std::erase_if(slots_, [&](const auto& slot) {
    if (slot == staged_ || !slot->available())
      return false;
    reserved_ -= slot->capacity;
    return true;
  });
}

void LiveFramePacer::Pressure(bool allocation_failure) noexcept {
  // A real allocation refusal bounds future growth by the bytes we actually
  // acquired. Smaller frames and retiring readers can still restore depth.
  if (allocation_failure)
    budget_ = std::min(budget_, reserved_ + assist_bytes_);
  staged_.reset();
  if (sequence_)
    pictures_ = {};
  retained_ = sequence_ = 0;
  clock_ = {};
  refused_ = trim_ = true;
  TrimIdle();
}

bool LiveFramePacer::TrimRequested() noexcept {
  return std::exchange(trim_, false);
}

bool LiveFramePacer::YieldForAssist(std::size_t required) noexcept {
  if (required <= budget_ && reserved_ <= budget_ - required)
    return false;
  TrimIdle();
  if (required > budget_ || reserved_ > budget_ - required)
    Pressure();
  return true;
}

cudaError_t LiveFramePacer::Enqueue(const LiveDetectionCompletion& source, cudaStream_t stream,
                                    std::shared_ptr<void>& custody) noexcept {
  staged_.reset();
  const auto& frame = *source.pixels_;
  if (frame.pixel_stride() != DeviceFrameView::channels || !frame.valid()) {
    Pressure();
    return cudaSuccess;
  }
  const auto pitch = std::size_t{frame.width} * DeviceFrameView::channels;
  needed_ = aligned(pitch * frame.height);
  detail::AnalysisCopyBatch<runtime::kMaximumAnalysisRegions *
                            runtime::kAnalysisDeviceBufferMembers.size()>
      batch;
  // All counts are known and validated by the compact product. Drop every
  // unused plane, including provider-reserved but uninitialized tails.
  std::inplace_vector<runtime::AnalysisAnnotationStorage, runtime::kMaximumAnalysisRegions>
      annotations;
  for (const auto& original : *source.annotations_) {
    auto& annotation = annotations.emplace_back(original);
    const auto rows = annotation.count.value();
    annotation.value_capacity = rows;
    if (!rows)
      annotation.masks_available = annotation.proposals_available = annotation.keypoints_available =
          false;
    annotation.ranking.reset();
    runtime::visit_analysis_planes(
        annotation, [&]<std::meta::info>(runtime::AnalysisPlaneRule rule,
                                         runtime::AnalysisDeviceBuffer& plane) {
          if (!annotation.initialized(rule.head)) {
            plane = {};
            return;
          }
          const auto bytes = plane.shape.bytes(plane.element_type, rows);
          if (needed_ > budget_ || bytes > budget_ - needed_) {
            needed_ = budget_ + 1;
            return;
          }
          batch.Stage(reinterpret_cast<const void*>(plane.address), bytes);
          plane.shape.extents[0] = static_cast<std::uint32_t>(rows);
          plane.capacity_bytes = bytes;
          plane.address = needed_;
          needed_ += aligned(bytes);
        });
  }
  if (!clock_.needs_copy())
    return cudaSuccess;
  // Prefer the smallest available fit. Only grow an undersized slot when
  // no fitting one exists, and never count an escaped read as available.
  for (const auto& candidate : slots_) {
    if (!candidate->available())
      continue;
    const auto held = staged_ ? staged_->capacity : 0;
    if (!staged_ || (held < needed_ ? candidate->capacity > held
                                    : candidate->capacity >= needed_ && candidate->capacity < held))
      staged_ = candidate;
  }
  const auto old = staged_ ? staged_->capacity : 0;
  const auto room = budget_ - std::min(budget_, assist_bytes_);
  // After a sustained size decrease, let oversized slots return their
  // surplus as they become idle. This makes the smaller target cost real
  // before ramping up, even when all prior slots were high-water allocations.
  const bool shrink = old > std::max({previous_peak_, peak_, needed_}) &&
                      room / old < readers_ + kLiveTrackingHistory + 1;
  const auto charge = shrink ? needed_ : std::max(needed_, old);
  const auto fits = [&] {
    return charge <= room && reserved_ - old <= room - charge;
  };
  if (!fits())
    TrimIdle();
  if (!fits() || (!staged_ && slots_.size() >= readers_ + kLiveTrackingHistory + 1)) {
    Pressure();
    return cudaSuccess;
  }
  try {
    if (!staged_)
      staged_ = slots_.emplace_back(std::make_shared<Slot>(*source.origin_));
    staged_->annotations.assign(annotations.begin(), annotations.end());
  } catch (const std::bad_alloc&) {
    Pressure(true);
    return cudaSuccess;
  }
  auto& device = *staged_;
  auto& h = device.storage.handles();
  const auto allocation_pressure = [this]() noexcept {
    static_cast<void>(cudaGetLastError());
    Pressure(true);
    return cudaSuccess;
  };
  if (!h.event) {
    const auto status = cudaEventCreateWithFlags(&h.event, cudaEventDisableTiming);
    if (status == cudaErrorMemoryAllocation)
      return allocation_pressure();
    if (status != cudaSuccess)
      return status;
  }
  if (shrink || needed_ > device.capacity) {
    auto status = h.allocation
                      .AllocateCandidate([&](void*& address) {
                        return cudaMallocAsync(&address, needed_, stream);
                      })
                      .failure;
    if (status == cudaErrorMemoryAllocation || status == cudaErrorNotSupported)
      return allocation_pressure();
    if (status != cudaSuccess)
      return status;
    custody = staged_;
    status =
        h.allocation.PromoteCandidate([&](void* address) { return cudaFreeAsync(address, stream); })
            .failure;
    if (status != cudaSuccess)
      return status;
    reserved_ = reserved_ - device.capacity + needed_;
    device.capacity = needed_;
  }
  custody = staged_;
  const auto address = reinterpret_cast<std::uintptr_t>(h.allocation.active());
  device.image = DeviceFrameMetadata::From(frame).View(
      0, address, pitch, {frame.width, frame.height}, pitch * frame.height, h.event, nullptr);
  for (auto& annotation : device.annotations)
    runtime::visit_analysis_planes(
        annotation,
        [&]<std::meta::info>(runtime::AnalysisPlaneRule, runtime::AnalysisDeviceBuffer& plane) {
          if (plane.address) {
            plane.address += address;
            batch.Bind(reinterpret_cast<void*>(plane.address));
          }
        });
  auto status =
      cudaMemcpy2DAsync(h.allocation.active(), pitch, reinterpret_cast<const void*>(frame.pixels),
                        frame.pitch_bytes, pitch, frame.height, cudaMemcpyDeviceToDevice, stream);
  if (status == cudaSuccess)
    status = batch.Submit(stream);
  return status == cudaSuccess ? cudaEventRecord(h.event, stream) : status;
}

void LiveFramePacer::Detach(LiveDetectionCompletion& source, const LiveCandidateProduct& raw) {
  if (!staged_)
    return;
  try {
    auto lease = std::make_shared<Slot::Lease>(staged_);
    staged_->idle.store(false, std::memory_order_relaxed);
    auto read = std::make_shared<Slot::Read>(lease);
    // Compact validation can discard an entire model after playback copies were issued.
    if (!source.complete())
      for (std::size_t i = 0; i < staged_->annotations.size(); ++i)
        if (!raw.regions()[i].executed)
          staged_->annotations[i] = {.source_region = staged_->annotations[i].source_region};
    staged_->candidates.Detach(raw, staged_->annotations, {lease, source.origin_->device});
    // Install before the completion escapes to collection. Keep, Hold and
    // the original automatic receipt all share one exact completion identity.
    source.pixels_ = {lease, &staged_->image};
    source.annotations_ = {lease, &staged_->annotations};
    source.candidates_ = {std::move(read), &staged_->candidates};
    refused_ = false;
  } catch (const std::bad_alloc&) {
    Pressure(true);
  }
}

void LiveFramePacer::Center(LiveAnalyzedInput& selected) const {
  const auto& tracking = selected.display.tracking;
  auto decisions = std::make_shared<LiveFrameDecisions>(*selected.decisions);
  decisions->tracking = tracking;
  const auto at = sequence_ - selected.pacing.frames;
  const auto radius = std::min(selected.pacing.frames, tracking.history_frames / 2);
  for (const auto& group : decisions->groups) {
    if (!group.association || !decisions->candidates[group.representative].display ||
        decisions->Clipped(group))
      continue;
    auto sum = group.box;
    float weight = 1;
    // Include only complete pairs from this track. At a track boundary shorten
    // both sides equally, avoiding a lagging centroid during startup and loss.
    for (std::uint32_t i = 1; i <= radius && i < at; ++i) {
      const auto lookup = [&](std::uint64_t position) -> const Observation* {
        const auto& observations = observations_[position % observations_.size()];
        const auto it =
            std::ranges::lower_bound(observations, group.association, {}, &Observation::id);
        return it != observations.end() && it->id == group.association ? &*it : nullptr;
      };
      const auto* left = lookup(at - i);
      const auto* right = lookup(at + i);
      if (!left || !right)
        break;
      const auto factor = i * 2 == tracking.history_frames ? .5F : 1.F;
      for (std::size_t axis = 0; axis < sum.size(); ++axis)
        sum[axis] += (left->box[axis] + right->box[axis]) * factor;
      weight += 2 * factor;
    }
    for (auto& axis : sum)
      axis /= weight;
    decisions->candidates[group.representative].display_box = sum;
  }
  selected.decisions = std::move(decisions);
}

LiveAnalyzedInput LiveFramePacer::Select(const LiveAnalyzedInput& newest, std::uint64_t decided_ns,
                                         std::size_t active_assist) {
  const auto& tracking = newest.display.tracking;
  const auto arrival = newest.source()->arrival;
  const auto picture = [&](std::uint64_t position) -> Picture& {
    return pictures_[position % pictures_.size()];
  };
  if (sequence_) {
    const auto& prior = picture(sequence_).input;
    if (prior.generation() != newest.generation() ||
        prior.source()->arrival.session != arrival.session ||
        prior.source()->capture != newest.source()->capture) {
      pictures_ = {};
      clock_ = {};
      retained_ = sequence_ = 0;
    }
  }
  const auto prior_depth = clock_.depth();
  const auto requested =
      std::ranges::any_of(newest.decisions->groups,
                          [&](const auto& group) { return visible(newest, group); })
          ? tracking.history_frames
          : 0U;
  const auto assist = (newest.preview ? newest.preview->capacity : 0) +
                      (newest.decisions->refined ? newest.decisions->refined->capacity : 0);
  const auto retained = assist + (staged_ ? staged_->capacity : 0);
  // Size for recent initialized prefixes, counting real resident assistance
  // and every detached read still held outside the playback queue.
  if (samples_ == LivePlaybackClock::kRampIntervals) {
    if (previous_peak_ > peak_ && previous_peak_ > budget_ / (readers_ + kLiveTrackingHistory + 1))
      trim_ = true;
    previous_peak_ = std::exchange(peak_, 0);
    samples_ = 0;
  }
  ++samples_;
  peak_ = std::max(peak_, needed_ + assist);
  const auto peak = std::max<std::size_t>({1, peak_, previous_peak_});
  auto busy = active_assist;
  for (const auto& slot : slots_)
    if (!slot->available())
      busy += slot->capacity;
  const auto external = busy - std::min(busy, retained_ + retained);
  const auto slots = budget_ / peak;
  const auto headroom = 1 + std::max(readers_, 1 + (external + peak - 1) / peak);
  const auto available = slots > headroom ? static_cast<std::uint32_t>(std::min<std::size_t>(
                                                slots - headroom, kLiveTrackingHistory))
                                          : 0;
  if (!clock_.advance(arrival, requested, available))
    return {};
  ++sequence_;
  auto& current = observations_[sequence_ % observations_.size()];
  current.clear();
  for (const auto& group : newest.decisions->groups)
    if (group.association && newest.decisions->candidates[group.representative].display)
      current.push_back({group.association, group.box});
  std::ranges::sort(current, {}, &Observation::id);
  const auto depth = clock_.depth();
  // Free each consumed or skipped entry once, without scanning GPU history.
  for (auto position = sequence_ - 1 - prior_depth; position < sequence_ - depth; ++position) {
    auto& old = picture(position);
    retained_ -= old.bytes;
    old = {};
  }
  picture(sequence_) = {newest, decided_ns, retained};
  retained_ += retained;
  auto& chosen = picture(sequence_ - depth);
  auto input = chosen.input;
  input.display = newest.display;
  input.pacing = {depth, requested, arrival.ordinal - input.source()->arrival.ordinal,
                  static_cast<double>(decided_ns - chosen.decided_ns) / 1'000'000.,
                  requested && (refused_ || requested > available)};
  if (requested || depth || input.decisions->tracking != tracking)
    Center(input);
  staged_.reset();
  return input;
}
}  // namespace mmltk::backend::media::live
