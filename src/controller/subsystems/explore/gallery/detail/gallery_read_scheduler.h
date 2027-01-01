#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>
#include <cuda_runtime_api.h>
#include "backend/data/compiled/compiled_dataset.h"
#include "backend/data/compiled/compiled_format.h"
#include "backend/data/compiled/compiled_image_stream.h"
#include "controller/contracts/diagnostic_context.h"
#include "controller/presentation/runtime/visual_diagnostics.h"
#include "controller/subsystems/explore/explore_algorithm.h"
#include "gallery_thumbnail_cache.h"
#include "gallery_payload.h"
#include "frameworks/gpu/cuda/device_execution.h"

namespace mmltk::controller {
class ExploreAcceptanceGate;
struct ExploreNativeConfiguration;
}  // namespace mmltk::controller

namespace mmltk::controller::explore_detail {
struct GalleryProductState;
class GalleryStream;

/// Schedules physical image reads independently of stream transactions and mutable product state.
/// Only the transaction inspects lanes under the owner lock. Callbacks remain independent of its
/// mutable product.
class GalleryReadScheduler final {
  friend class GalleryStream;
  friend class GalleryStreamProbe;

public:
  /// Allocates a lane per worker plus detail storage and rejects insufficient CPU affinity.
  GalleryReadScheduler(std::size_t, const mmltk::frameworks::gpu::DeviceExecution&,
                       const ExploreNativeConfiguration&);
  /// Prevents copying stream callbacks tied to this scheduler.
  GalleryReadScheduler(const GalleryReadScheduler&) = delete;
  /// Protects existing lane addresses and stream ownership against reassignment.
  GalleryReadScheduler& operator=(const GalleryReadScheduler&) = delete;

private:
  /// Tracks physical input custody from reservation through consumer settlement.
  enum class LaneState : std::uint8_t {
    /// Makes the lane available for a new demand.
    Idle,
    /// Reserves the lane while payload and transfer storage are configured.
    Preparing,
    /// Marks submitted input awaiting reader admission.
    Queued,
    /// Indicates that the reader accepted the current generation.
    Reading,
    /// Holds a settled read until image transfer completion arrives.
    AwaitingTransfer,
    /// Makes valid transferred input available for GPU rendering.
    InputReady,
    /// Retains settled obsolete input for possible rebinding or discard.
    StaleReady,
    /// Protects lane storage while submitted GPU consumers still need it.
    GpuPending,
    /// Indicates GPU consumption has settled for publication or reuse.
    GpuComplete,
    /// Preserves a lane error for handling against its demand generation.
    Failed,
  };

  /// Partitions lane-local metadata storage independently of assembled batch descriptors.
  struct PayloadLayout final {
    /// Locates the image card descriptor in bytes from the lane payload start.
    std::size_t card = 0U;
    /// Gives the byte offset and count of instance descriptors.
    StorageSpan annotations{};
    /// Describes the aligned array of source mask intervals.
    StorageSpan rle{};
    /// Locates packed source keypoints and records their number.
    StorageSpan joints{};
    /// Locates the destination tile record within the pinned payload in bytes.
    std::size_t tile = 0U;
    /// Marks the float-aligned boundary preceding lane-local donor metadata.
    std::size_t donor_pixels = 0U;
    /// Locates the optional packed donor instance in bytes.
    std::size_t donor_instance = 0U;
    /// Byte offset of four normalized coordinates for an optional donor box.
    std::size_t donor_box = 0U;
    /// Locates mask runs belonging to the selected donor instance.
    StorageSpan donor_rle{};
    /// Specifies the packed donor joint range within this payload.
    StorageSpan donor_joints{};
    /// Locates the aligned donor bit mask in bytes.
    std::size_t donor_mask = 0U;
    /// Measures the full lane metadata allocation requirement in bytes.
    std::size_t bytes = 0U;
    /// Measures one compiled three-channel floating point image in bytes.
    std::size_t pixel_bytes = 0U;
    /// Counts 64-bit words covering the optional donor image mask.
    std::size_t donor_mask_words = 0U;
  };

  /// Names the immutable card evidence retained after lane settlement.
  using TileMeaning = GalleryTileMeaning;

  /// Keeps source leases, payload placement and asynchronous completion state together.
  struct Lane final {
    /// Binds a stable lane index to stream-owned metadata storage.
    Lane(const std::size_t lane_index,
         const mmltk::backend::data::CompiledImageStream::Buffer& storage)
        : pinned(storage), index(lane_index) {}

    /// Borrows the pinned metadata buffer for this stream slot.
    const mmltk::backend::data::CompiledImageStream::Buffer& pinned;
    /// Pins the compiled source through reading and consumption.
    std::shared_ptr<const mmltk::backend::data::CompiledDataset> store;
    /// Captures source and transformation identity for later reuse checks.
    GalleryThumbnailCache::Identity identity{};
    /// Describes the current positions and capacities of lane-local data.
    PayloadLayout layout{};
    /// Addresses this physical slot in the compiled image stream.
    std::size_t index = 0U;
    /// Controls when storage can be read, rebound or returned to scheduling.
    LaneState state = LaneState::Idle;
    /// Identifies the physical descriptors permitted to submit work and update the atlas. Fully
    /// submitted cache writes can finish for newer demand. Failure and cancellation follow the
    /// demand generation.
    std::uint64_t generation = 0U;
    /// Reserves in-flight input for newer demand without rewriting callback-visible physical facts.
    std::uint64_t reserved_generation = 0U;

    /// Selects the reservation generation when deciding cancellation or failure relevance.
    [[nodiscard]] std::uint64_t DemandGeneration() const noexcept {
      return reserved_generation != 0U ? reserved_generation : generation;
    }

    /// Identifies the tile submission for transfer correlation.
    std::uint64_t tile_generation = 0U;
    // CLEANUP-IGNORE: Lane correlation, compiled identity and raster demand have distinct custody from diagnostic and graphics ABI
    // records.
    /// Links optional diagnostics across read, transfer and rendering activity.
    contracts::DiagnosticLink diagnostic_link{};
    // CLEANUP-IGNORE: Physical lane scheduling fields are private execution state, not a shared scalar schema.
    /// Names the physical compiled image being read.
    std::uint32_t compiled_index = 0U;
    /// Selects the visible card or cache destination used by tile descriptors.
    std::uint32_t destination_slot = 0U;
    /// Tracks the current order position assigned to the physical read.
    std::size_t position = 0U;
    /// Preserves an incoming order position until the old callback settles.
    std::size_t reserved_position = 0U;
    /// Indexes physical thumbnail storage selected for the pending write.
    std::size_t cache_slot = 0U;
    /// Identifies native overlay settings associated with submitted semantic pixels.
    std::uint64_t semantic_identity = 0U;
    /// Selects a writable clean cache bank while protecting prior pixels.
    std::uint8_t cache_bank = 0U;
    /// Selects independent writable storage for the corresponding overlay.
    std::uint8_t semantic_bank = 0U;
    /// Measures each destination square in pixels.
    std::uint32_t card_extent = 0U;
    /// Supplies the grid stride in cards for destination coordinate calculation.
    std::uint32_t columns = 1U;
    /// Identifies the logical starting row of the assigned viewport.
    std::uint32_t first_row = 0U;
    /// Determines repeatable image transformations and donor selection for this source.
    std::uint64_t preview_key = 0U;
    /// Distinguishes speculative neighboring work from immediately visible demand.
    bool prefetch = false;
    /// Records arrival of the independent image transfer completion.
    bool transfer_ready = false;
    /// Selects direct donor projection for required DMA source transport.
    bool project_donor = false;
    /// Indicates the read produced input eligible for consumer reuse.
    bool read_valid = false;
    /// Identifies the compiled image supplying copy-paste support.
    std::uint32_t donor_index = 0U;
    /// Locates the selected instance in the donor's original label order.
    std::size_t donor_ordinal = 0U;
    /// Holds a noncrowd donor when preview selection found an eligible instance.
    std::optional<mmltk::backend::data::PackedInstance> donor_instance;
    /// Retains asynchronous failure until the scheduler reconciles this lane.
    std::exception_ptr failure{};
    /// Pins prepared tile meaning until GPU work settles or is withdrawn.
    std::shared_ptr<const TileMeaning> pending_meaning;
  };

  /// Admits a queued lane and rechecks current demand after unlocked read observers.
  bool BeginReadLane(const std::size_t lane_index);
  /// Reconciles the read outcome with transfer readiness and optional held-completion controls.
  void FinishReadLane(const std::size_t lane_index, std::exception_ptr failure,
                      const bool read) noexcept;
  /// Classifies the input as waiting, ready, failed or stale for current demand.
  void PublishInput(Lane& lane);
  /// Records transfer completion and wakes consumers when the read is already settled.
  void FinishTransfer(std::size_t index, std::exception_ptr failure) noexcept;
  /// Emits gated fixture observations associated with a physical lane.
  void AcceptanceDiagnostic(const VisualDiagnosticOperation operation, const Lane& lane,
                            const std::uint64_t detail) const noexcept;
  /// Populates pinned card and annotation metadata including optional donor support.
  void ReadLanePayload(Lane& lane);
  /// Marks GPU consumption complete or failed and wakes the gallery consumer.
  void CompleteLane(const std::size_t lane_index, std::exception_ptr failure) noexcept;
  /// Produces a stream callback borrowing the scheduler through consumer settlement.
  mmltk::backend::data::CompiledImageStream::CompletionObserver LaneCompletion() noexcept;
  /// Submits the source and optional donor together with generation cancellation.
  void SubmitRead(Lane& lane, const bool observed);
  /// Computes aligned payload requirements and rejects overflow or excessive annotation data.
  PayloadLayout LayoutFor(const GalleryProductState& product, const std::uint32_t compiled_index,
                          const bool has_donor, const std::size_t donor_rle_count,
                          const std::size_t donor_joint_count) const;
  /// Writes tile geometry and generation into the lane's pinned payload.
  static void StoreDestination(Lane&, std::uint64_t sequence,
                               std::optional<std::uint32_t> prefetch_row);
  /// Chooses deterministic donors and reserves metadata and pixel capacity for grouped reads.
  void PrepareLaneStorage(const GalleryProductState& product, Lane& lane,
                          std::uint32_t compiled_index, std::uint32_t slot,
                          std::uint64_t generation, std::optional<std::uint32_t> prefetch_row);
  /// Ranks visible cards first and orders neighbors by scroll direction.
  void Prioritize(GalleryProductState& product);
  /// Claims a compatible unfilled cache position without duplicating scheduled input.
  bool ReserveInput(const GalleryProductState& product, Lane& lane);
  /// Returns settled storage and revisits any still-unfilled reservation skipped by scheduling.
  void DiscardSettledInput(const GalleryProductState& product, Lane& lane);
  /// Reserves compatible in-flight reads and directly rebinds only settled inputs.
  void ReconcileInitializationLane(const GalleryProductState& product,
                                   const GalleryThumbnailCache* incumbent, Lane& lane);
  /// Assigns settled valid input to the current position or releases its reservation.
  void RebindInput(const GalleryProductState& product, const GalleryThumbnailCache* incumbent,
                   Lane& lane);
  /// Queues priority work on idle lanes while preserving outstanding physical reads.
  void StartIdleLanes(const GalleryProductState& product, const GalleryThumbnailCache* incumbent);
  /// Tests for current visible input ready for foreground drawing.
  bool HasReadyTiles() const;
  /// Shares the completion wakeup under the lane lock.
  void SetReadySink(ExploreAlgorithm::GalleryReadySink sink);
  /// Cancels local readers without terminating acceptance controls shared with replacement
  /// runtimes.
  void StopIngress() noexcept;
  /// Waits for stream consumers and synchronizes the separate detail lane.
  void SettleConsumers();
  /// Restores usable input after GPU settlement and releases detail ownership.
  void RestoreSettledLanes();
  /// Cancels and synchronizes image reads before dropping active lane references.
  void QuiesceReads(std::size_t);
  /// Clears generation, scheduling and payload facts after physical work is quiescent.
  void ResetLogical();
  /// Returns input custody through a stream-ordered consumer completion callback.
  void ReleaseLane(Lane&, cudaStream_t);

  /// Binds demand observation exactly once and rejects subsequent installation.
  void SetCurrentDemand(ExploreDemandCheck check) {
    if (demand_bound_)
      throw std::logic_error("Explore gallery demand is already bound");
    current_demand_ = std::move(check);
    demand_bound_ = true;
  }

  /// Builds a device and generation observation for a scheduler operation.
  [[nodiscard]] VisualDiagnosticFact Diagnostic(const VisualDiagnosticOperation operation,
                                                const std::uint64_t generation) const noexcept {
    return {.system = contracts::DiagnosticOwner::Explore,
            .operation = operation,
            .device = device_,
            .generation = generation};
  }

  /// Adds destination, compiled identity and reservation evidence to lane diagnostics.
  [[nodiscard]] VisualDiagnosticFact LaneDiagnostic(const VisualDiagnosticOperation operation,
                                                    const Lane& lane) const noexcept {
    auto fact = Diagnostic(operation, lane.generation);
    fact.value = lane.destination_slot;
    fact.detail = lane.compiled_index;
    fact.context.demand.demand_generation = lane.DemandGeneration();
    fact.context.link = lane.diagnostic_link;
    return fact;
  }

  /// Shares optional deterministic controls with integration read callbacks.
  std::shared_ptr<ExploreAcceptanceGate> acceptance_;
  /// Receives opt-in read and transfer observations.
  VisualDiagnosticSink diagnostics_{};
  /// Records the GPU ordinal associated with scheduled image work.
  int device_ = 0;
  /// Owns grouped readers, transfer buffers and GPU consumer tracking.
  mmltk::backend::data::CompiledImageStream image_stream_;
  /// Protects shared lanes during stream transactions and callback state changes.
  mutable std::mutex lanes_mutex_;
  /// Keeps gallery lane addresses stable while callbacks retain their indices.
  std::vector<std::unique_ptr<Lane>> lanes_;
  /// Reserves an independent detail slot so gallery inputs survive detail preparation.
  std::unique_ptr<Lane> detail_lane_;

  /// Returns the physical gallery lane or the additional detail lane by index.
  [[nodiscard]] Lane& LaneAt(std::size_t index) noexcept {
    return index == lanes_.size() ? *detail_lane_ : *lanes_[index];
  }

  /// Keeps the installed callback target alive across unlocked notifications.
  std::shared_ptr<const ExploreAlgorithm::GalleryReadySink> ready_sink_;
  /// Advertises the local generation eligible to produce gallery work.
  std::atomic<std::uint64_t> desired_generation_{0U};
  /// Checks controller demand without retaining the parent subsystem.
  ExploreDemandCheck current_demand_{};
  /// Prevents replacement of demand checks after initial binding.
  bool demand_bound_ = false;

  /// Requires a nonzero generation accepted by both scheduler and controller.
  [[nodiscard]] bool Current(std::uint64_t generation) const noexcept {
    return generation != 0U && generation == desired_generation_.load(std::memory_order_acquire) &&
           current_demand_(generation);
  }

  /// Counts discarded obsolete work across asynchronous completion paths.
  std::atomic<std::size_t> stale_discarded_{0U};
  /// Sequences destination tile descriptors independently of viewport generation.
  std::uint64_t next_tile_generation_ = 0U;
  /// Records the generation claiming each cache slot to prevent duplicate reads.
  std::vector<std::uint64_t> scheduled_slots_;
  /// Maps each cache slot to its current scheduling priority.
  std::vector<std::size_t> priority_rank_;
  /// Tracks the next priority entry to consider when capacity returns.
  std::size_t next_priority_ = 0U;
};
}  // namespace mmltk::controller::explore_detail
