#pragma once
#include "data_loading_options.h"
#include <cstddef>
#include <cstdint>
#include <span>
#include <cuda_runtime_api.h>
#include <memory>
#include <string>
#include <stdexcept>
#include <optional>
#include <stop_token>
#include "frameworks/gpu/cuda/device_execution.h"
#include "backend/data/compiled/compiled_dataset.h"
#include "common/concurrency/worker_pool.h"
#include "backend/imaging/resample/image_resize.h"

namespace mmltk::frameworks::gpu {
class TerminalCudaRetirementOwner;
}

namespace mmltk::backend::data {
class CompiledSourceReader;
struct DatasetIndexSchedule;

/// Borrowed view of logical rows. A checkout expires on release, while an
/// annotation-only description borrows its schedule and source.
struct Batch {
  /// Per-occurrence identities in logical order, empty for an unkeyed schedule.
  std::span<const std::uint64_t> draw_keys{};
  /// Scheduled microbatch identity, zero when the schedule omits it.
  std::uint64_t microbatch_key = 0;
  /// Number of active rows, including a possible short final batch.
  size_t num_images = 0;
  /// Contiguous device RGB when materialized. Order the consumer after transfer first.
  const float* device_images = nullptr;
  /// Borrowed issuer for ranged reads. Pass active image indices and the stop token
  /// to its images visitor and submit all fragment reads on the consumer stream.
  CompiledSourceReader* ranges = nullptr;
  /// Source of physical slots and unstaged annotations. Keep the loader alive.
  const CompiledDataset* source = nullptr;

  /// Whether the view has contiguous device pixels or a checked-out ranged source.
  [[nodiscard]] bool has_images() const noexcept {
    return device_images || (ranges && owner && image_indices);
  }

  /// Optional staged annotations indexed by logical row.
  const ImageAnnotations* annotation_views = nullptr;
  /// Physical source slots in logical row order. Repeated draws may share a slot.
  const uint32_t* image_indices = nullptr;
  /// Loader ring position held by this checkout.
  size_t slot_index = 0;
  /// Generation of the checkout. A reused position invalidates older leases.
  uint64_t lease_id = 0;
  /// Identity of the issuing loader state used to reject foreign checkouts.
  const void* owner = nullptr;
  /// Non-owning handle to the storage retained through outstanding image work.
  std::weak_ptr<const void> image_custody{};
  /// Logical byte extent of the active image rows.
  std::size_t image_capacity_bytes = 0;
  /// Optional class interpretation for staged annotations, overriding the source catalog.
  std::shared_ptr<const catalog::ClassCatalog> annotation_catalog{};
  /// Cancellation token to propagate to reads of borrowed image ranges.
  std::stop_token stop{};

  /// Return the annotation override or the backing source catalog, if present.
  [[nodiscard]] std::shared_ptr<const catalog::ClassCatalog> class_catalog() const noexcept {
    return annotation_catalog ? annotation_catalog : source ? source->class_catalog() : nullptr;
  }

  /// Look up annotations by logical row, resolving the physical slot only when needed.
  /// Reject an out-of-range row or a view with neither staged nor source annotations.
  [[nodiscard]] ImageAnnotations annotations(std::size_t image) const {
    if (image >= num_images)
      throw std::out_of_range("batch annotation image");
    if (annotation_views)
      return annotation_views[image];
    if (!source || !image_indices)
      throw std::logic_error("batch annotation source unavailable");
    return source->annotations(image_indices[image]);
  }
};

/// Schedules compiled images and owns the ring that backs borrowed batches.
/// Release each successful checkout, including on error, before starting another epoch.
class DatasetLoader {
public:
  /// Source, scheduling, transfer and device choices retained by the loader.
  struct Config {
    /// Split path to open, checked against the supplied source when sharing a mapping.
    std::string compiled_path{};
    /// Optional admitted split shared by readers to avoid reopening the index.
    std::shared_ptr<const CompiledDataset> source{};
    /// Optional shared CPU workers for bounded physical reads.
    std::shared_ptr<mmltk::common::concurrency::WorkerPool> reader_pool{};
    /// Maximum logical rows in a checkout, including repeated scheduled draws.
    size_t batch_size = 32;
    /// Use block-local shuffling for ordinary epochs. An explicit schedule supplies its own order.
    bool shuffle = true;
    /// Initial shuffle seed advanced once per ordinary shuffled epoch.
    uint64_t seed = 42;
    /// CUDA device receiving the prepared batches.
    int device_id = 0;
    /// Upper bound on active ring slots, reduced to the useful batch count.
    int prefetch_factor = 6;
    /// CPU ceiling across useful gather chunks. Zero uses the prefetch factor.
    int gather_workers = 0;
    /// CPU placement preference when resolving device execution.
    std::string cpu_affinity{};
    /// First ordinary batch ordinal assigned to this shard.
    uint32_t batch_shard_rank = 0;
    /// Stride between successive ordinary batch ordinals on the same shard.
    uint32_t batch_shard_count = 1;
    /// Omit the incomplete trailing ordinary batch.
    bool drop_last = false;
    /// Cap the ordered prefix before read-ahead. Zero consumes the full schedule.
    std::size_t limit_images = 0;
    /// Reserve annotation staging alongside image reads when supported by the route.
    bool stage_annotations = true;
    /// Transfer and locality options for the source reader.
    DataLoadingOptions loading{};
    /// Operation cancellation observed during acquisition and physical reads.
    std::stop_token stop{};
    /// Rank passed to the transfer layer for this operation.
    unsigned operation_rank{};
    /// Preselected device placement. Omit to resolve placement from topology and affinity.
    std::optional<mmltk::frameworks::gpu::DeviceExecution> execution{};
    /// Allow partial shard placement when the schedule uses only admitted source slots.
    bool compatible_shards = false;
  };

  /// Open or reuse the split, admit its transfer route and allocate bounded ring storage.
  /// A consumer completion recorder is required before any slot can be reused.
  explicit DatasetLoader(
      const Config& config,
      std::shared_ptr<mmltk::frameworks::gpu::TerminalCudaRetirementOwner> retirement = {},
      decltype(&cudaEventRecord) record_consumer = &cudaEventRecord);
  /// Stop acquisition and retire reads before destroying state referenced by callbacks.
  ~DatasetLoader();
  /// Keep the checkout ring and its worker callbacks bound to one loader.
  DatasetLoader(const DatasetLoader&) = delete;
  /// Prevent replacement of a loader while consumers may hold its leases.
  DatasetLoader& operator=(const DatasetLoader&) = delete;

  /// Start the next ordinary epoch after returning all outstanding batches.
  void begin_epoch();

  /// Retain a schedule and resume at an image offset on a batch boundary.
  /// Reject unadmitted slots, inconsistent occurrence keys and oversized batches.
  void begin_epoch(std::shared_ptr<const DatasetIndexSchedule>, std::size_t resume_offset = 0);

  /// Read the operation stop token supplied in the configuration.
  [[nodiscard]] bool stop_requested() const noexcept;

  /// Wait for the next ordered checkout, starting the first epoch on demand.
  /// @details Wait on the host with wait_batch or order a consumer stream with handoff_batch
  /// before using the device pixels. Release every successful checkout before the next epoch.
  /// A retained transfer or release failure is rethrown before testing for cancellation.
  /// @param out Receives a borrowed view on success. Its storage expires on release.
  /// @return True for a new checkout. False at the end of the epoch or on cancellation.
  bool next_batch(Batch& out);

  /// Allow a stop token to cancel this acquisition while waiting for the next batch.
  /// @details Either the operation token or the supplied token can interrupt the wait.
  /// Cancellation leaves earlier checkouts with the caller. Release them before shutdown.
  /// @param out Receives the next borrowed view only when acquisition succeeds.
  /// @return True for a new checkout. False at the end of the epoch or on cancellation.
  bool next_batch(Batch& out, std::stop_token);

  /// Borrow scheduled annotations without checking out pixels. Keep the schedule
  /// alive and exclude this view from image handoff and release.
  [[nodiscard]] Batch describe_batch(const DatasetIndexSchedule&, std::size_t microbatch,
                                     std::size_t global_batch, std::size_t begin,
                                     std::size_t count) const;

  /// Borrow CPU pixels until release. Contiguous rows alias the source.
  /// Scattered GDR reads gather only on demand.
  [[nodiscard]] std::span<const float> host_images(const Batch& batch);

  /// Wait on the host for transfer completion for this lease.
  /// @param batch Active checkout issued by this loader. Waiting does not release it.
  void wait_batch(const Batch& batch);

  /// Order the supplied CUDA consumer stream after the checked-out transfer.
  /// @param batch Active checkout whose pixels the consumer will read.
  /// @param consumer_stream CUDA stream on which to order subsequent work.
  void handoff_batch(const Batch& batch, void* consumer_stream);

  /// Return a batch before stream handoff. Foreign and stale checkouts fail.
  /// @param batch Active checkout with no outstanding consumer work.
  void release_batch(const Batch& batch);

  /// After handoff, release on the stream ordered after every consumer read.
  /// @details Refill waits for completion. A failed release preserves the checkout and stops admission.
  /// @param batch Active checkout handed off for device work.
  /// @param consumer_stream CUDA stream ordered after the last consumer of this batch.
  void release_batch(const Batch& batch, void* consumer_stream);

  /// Wait for the underlying image stream's outstanding transfers and consumer work.
  void synchronize();

  /// Stop and join CPU workers once while preserving checked-out GPU storage.
  void stop_workers();

  /// Number of eligible source images before scheduling, repetition or sharding.
  [[nodiscard]] size_t num_images() const;
  /// Batch count after applying the active schedule and shard choices.
  [[nodiscard]] size_t num_batches() const;
  /// Rows admitted to this rank, including the actual size of its final batch.
  [[nodiscard]] size_t admitted_images() const noexcept;
  /// Compiled canvas width in pixels.
  [[nodiscard]] uint32_t image_width() const;
  /// Compiled canvas height in pixels.
  [[nodiscard]] uint32_t image_height() const;
  /// Number of foreground classes in the compiled source.
  [[nodiscard]] uint32_t num_classes() const;
  /// Maximum labels per eligible image used for staging bounds.
  [[nodiscard]] uint32_t max_instances_per_image() const;

  /// Borrow the split's immutable ordered class catalog.
  [[nodiscard]] const std::shared_ptr<const catalog::ClassCatalog>& class_catalog() const noexcept;
  /// Borrow the loader's shared reference to the admitted split.
  [[nodiscard]] const std::shared_ptr<const CompiledDataset>& compiled_source() const noexcept;
  /// Return a borrowed foreground name or reject an index outside the catalog.
  [[nodiscard]] const char* class_name(uint32_t id) const;
  /// Logical bytes in one planar float image.
  [[nodiscard]] size_t image_stride() const;
  /// Borrow the reader bound to the loader's transfer stream.
  [[nodiscard]] CompiledSourceReader& reader() const;

  /// Total number of instance records in the split.
  [[nodiscard]] size_t num_label_instances() const;
  /// Total number of mask runs in the split.
  [[nodiscard]] size_t num_rle_pairs() const;
  /// Scan eligible labels for a declared mask, including a present but empty mask.
  [[nodiscard]] bool masks_available() const;
  /// Read annotations by physical source slot independently of the batch order.
  [[nodiscard]] ImageAnnotations annotations(std::uint32_t slot) const;
  /// Borrow CPU pixels for a physical slot from a source that exposes a host view.
  [[nodiscard]] const float* image_pixels(std::uint32_t slot) const;

  /// Iterate the source's usable physical slots, skipping inactive holes.
  [[nodiscard]] auto eligible_slots() const { return compiled_source()->eligible_slots(); }

  /// Whether a physical slot can participate in sampling.
  [[nodiscard]] bool eligible(std::uint32_t slot) const {
    return compiled_source()->eligible(slot);
  }

  /// Resize policy needed to map between source and compiled coordinates.
  [[nodiscard]] mmltk::backend::imaging::resample::ImageResizeMode resize_mode() const;
  /// Borrow the physical index record, rejecting an inactive or out-of-range slot.
  [[nodiscard]] const ImageEntry& image_entry(std::uint32_t index) const;
  /// Reconstruct the transform for an eligible slot using its original dimensions.
  [[nodiscard]] mmltk::backend::imaging::resample::ImageResizeGeometry geometry(
      std::uint32_t index) const;

private:
  /// Holds the epoch cursors, ring state and callbacks that outlive asynchronous reads.
  struct Impl;
  /// Exclusive loader state retained until worker and transfer shutdown.
  std::unique_ptr<Impl> impl_;
};
}  // namespace mmltk::backend::data
