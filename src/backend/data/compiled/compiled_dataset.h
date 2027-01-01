#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <span>
#include <stop_token>
#include <string>
#include <system_error>
#include <vector>
#include "compiled_file_layout.h"
#include "compiled_format.h"
#include <ranges>
#include "backend/data/catalog/class_catalog.h"
#include <memory>
#include <optional>
#include "backend/imaging/resample/image_resize.h"
#include "common/io/file_memory.h"
#include "common/types/cancellation_observation.h"

namespace mmltk::common::concurrency {
class WorkerPool;
}

namespace mmltk::backend::data {
namespace tensor {
class Object;
}

namespace detail {
struct MigrationInput;
}
class CompiledFile;
class ProjectedImages;

/// Configures interruptible opening of a trusted compiler index without scanning slot payloads.
struct CompiledDatasetOpenOptions {
  /// Optionally borrow workers for copying the resident index and totaling published counts.
  mmltk::common::concurrency::WorkerPool* workers = nullptr;
  /// Supplies the stop observation used at bounded admission checkpoints.
  mmltk::common::concurrency::CancellationObservation cancellation{};
  /// Receives diagnostic progress from potentially concurrent workers without governing admission
  /// or lifetime.
  std::function<void(std::size_t completed, std::size_t total)> progress{};
};

/// Requests an image slot at a particular location in the destination batch.
struct CompiledImageRead {
  /// Selects the compiled slot which must be eligible for reading.
  std::uint32_t index = 0;
  /// Specifies the first byte of this image in the destination.
  std::size_t destination_offset = 0;
};

/// Retains compiled metadata, the resident image index and the sources needed for demand reads.
class CompiledDataset {
public:
  /// Selects the expected page access pattern for the opened dataset.
  enum class AccessPattern : std::uint8_t {
    /// Use ordinary filesystem read behavior.
    Normal,
    /// Advise forward access through the dataset.
    Sequential,
    /// Optimize advice for nonsequential sample selection.
    Random
  };
  /// Create an unopened dataset with no indexed slots.
  CompiledDataset() = default;
  /// Prevent copying mappings and borrowed index relationships.
  CompiledDataset(const CompiledDataset&) = delete;
  /// Disallow replacing the dataset through copied storage ownership.
  CompiledDataset& operator=(const CompiledDataset&) = delete;
  /// Transfer the admitted files and resident index to a new dataset.
  CompiledDataset(CompiledDataset&&) noexcept = default;
  /// Replace the current dataset with a moved admission and its retained sources.
  CompiledDataset& operator=(CompiledDataset&&) noexcept = default;
  /// Release resident storage and references to underlying data owners.
  ~CompiledDataset() = default;
  /// Open a path and build the resident index, translating open failures into system errors.
  [[nodiscard]] static CompiledDataset open(const std::filesystem::path& path,
                                            AccessPattern access = AccessPattern::Random,
                                            const CompiledDatasetOpenOptions& = {});
  /// Consume an admitted compiled file and load its index with the requested access pattern.
  [[nodiscard]] static CompiledDataset open(CompiledFile,
                                            AccessPattern access = AccessPattern::Random,
                                            const CompiledDatasetOpenOptions& = {});
  /// Return file access and mapping failures as error codes and throw on cancellation or a violated
  /// image limit.
  [[nodiscard]] static std::expected<CompiledDataset, std::error_code> open_source(
      const std::filesystem::path& path, std::size_t image_limit,
      const CompiledDatasetOpenOptions& = {});
  /// Borrow the selected source pathname for the dataset lifetime.
  [[nodiscard]] const std::filesystem::path& path() const noexcept;
  /// Borrow the local file or the live coordinator underlying a tensor object.
  [[nodiscard]] const common::io::FileHandle& file() const noexcept;
  /// Require a separately supplied path to identify the same admitted inode.
  void require_matching_path(const std::filesystem::path&) const;

  /// Borrow the complete tensor object when this dataset itself is a tensor split.
  [[nodiscard]] const std::shared_ptr<const tensor::Object>& object() const noexcept {
    return object_;
  }

  /// Resolve the physical RGB generation, which may differ from the owner of local annotation data.
  [[nodiscard]] const std::shared_ptr<const tensor::Object>& pixel_object() const noexcept;

  /// Check whether pixel reads require an external projection.
  [[nodiscard]] bool projected() const noexcept { return projection_ != nullptr; }

  /// Borrow the dataset's admitted header and logical layout facts.
  [[nodiscard]] const mmltk::backend::data::FileHeader& header() const noexcept;

  /// Expose the original header used to establish versioned source identity.
  [[nodiscard]] const FileHeader& source_header() const noexcept { return header_; }

  /// Borrow exact header, catalog and possible binding bytes or the tensor object identity.
  [[nodiscard]] std::span<const std::byte> source_metadata_bytes() const noexcept;
  /// Borrow foreground names in catalog order or an empty span without a catalog.
  [[nodiscard]] std::span<const std::string> class_names() const noexcept;

  /// Retain class and joint semantics by sharing the admitted catalog.
  [[nodiscard]] const std::shared_ptr<const catalog::ClassCatalog>& class_catalog() const noexcept {
    return catalog_;
  }

  /// Inspect the complete resident index including ineligible slots.
  [[nodiscard]] std::span<const mmltk::backend::data::ImageEntry> image_entries() const noexcept;

  /// Lazily enumerate eligible indices while the dataset remains alive.
  [[nodiscard]] auto eligible_slots() const {
    return std::views::iota(std::uint32_t{0}, header_.num_slots) |
           std::views::filter(
               [this](std::uint32_t slot) { return image_entries_[slot].eligible(); });
  }

  /// Check both the slot bound and its eligibility flag.
  [[nodiscard]] bool eligible(std::uint32_t slot) const noexcept {
    return slot < image_entries_.size() && image_entries_[slot].eligible();
  }

  /// Count all indexed slots including unusable entries.
  [[nodiscard]] std::size_t slot_count() const noexcept { return image_entries_.size(); }

  /// Report the precomputed number of slots admitted for reading.
  [[nodiscard]] std::size_t eligible_count() const noexcept { return eligible_count_; }

  /// Return the index total of packed instance labels.
  [[nodiscard]] std::size_t label_count() const noexcept { return label_count_; }

  /// Return the precomputed count of mask run pairs.
  [[nodiscard]] std::size_t run_count() const noexcept { return run_count_; }

  /// Read one annotation row, retaining row custody when raw storage cannot be mapped.
  [[nodiscard]] ImageAnnotations annotations(std::uint32_t slot) const;
  /// Borrow mapped annotation bytes for an eligible slot, requiring the owning annotation API for
  /// nonempty raw payloads.
  [[nodiscard]] std::span<const std::byte> label_payload(std::uint32_t slot) const;
  /// Locate pixel data by member offset or by logical resized stream position for a projection.
  [[nodiscard]] std::size_t pixel_offset(std::uint32_t slot) const;
  /// Report whether any eligible instance declares a mask, including a present mask with no
  /// foreground runs.
  [[nodiscard]] bool masks_available() const;
  /// Borrow an eligible image entry or throw for an unavailable slot.
  [[nodiscard]] const mmltk::backend::data::ImageEntry& image_entry(
      std::uint32_t compiled_index) const;
  /// Borrow packed labels from durable mapped storage for an eligible image.
  [[nodiscard]] std::span<const mmltk::backend::data::PackedInstance> image_labels(
      std::uint32_t compiled_index) const;
  /// Resolve a packed instance's bounded mask span from a mapped annotation row.
  [[nodiscard]] std::span<const mmltk::backend::data::RLEPair> instance_rle(
      std::uint32_t slot, const mmltk::backend::data::PackedInstance& instance) const;
  /// Check whether the complete tensor object uses enrolled raw region storage.
  [[nodiscard]] bool raw() const noexcept;

  /// Identify layouts requiring caller-owned scratch for CPU pixel demand.
  [[nodiscard]] bool needs_pixel_scratch() const noexcept { return raw() || projected(); }

  /// Borrow a mapped row or fill caller scratch for raw and projected pixels, returning an empty
  /// span on observed cancellation.
  [[nodiscard]] std::span<const float> cpu_pixels(std::uint32_t, std::vector<float>& scratch,
                                                  std::stop_token = {}) const;
  /// Borrow directly addressable float pixels, requiring a mappable image outside projection mode.
  [[nodiscard]] const float* image_pixels(std::uint32_t compiled_index) const;
  /// Compute the resize transform from recorded source dimensions and compiled geometry.
  [[nodiscard]] mmltk::backend::imaging::resample::ImageResizeGeometry geometry(
      std::uint32_t compiled_index) const;
  /// Bounds a single logical read chunk to sixteen MiB.
  static constexpr std::size_t read_chunk_bytes = 16U * 1024U * 1024U;
  /// Distinguishes annotation data from the image payload during range traversal.
  enum class ReadSection : std::uint8_t {
    /// Selects the used annotation bytes for an image.
    Labels,
    /// Selects the pixel extent of an image slot.
    Pixels
  };

  /// Describes one useful byte interval and where to place it for gathering.
  struct UsedRange {
    /// Selects the source and destination interpretation of the range.
    ReadSection section;
    /// Identifies the first byte in the selected source section or logical projection.
    std::size_t source_offset;
    /// Gives the destination byte offset for the beginning of this interval.
    std::size_t destination_offset;
    /// Counts useful bytes to read from the source.
    std::size_t bytes;
    /// Identifies the tensor member containing the requested data.
    std::uint32_t shard{};
  };

  /// Traverses borrowed reads and resident entries without materializing another index, coalescing
  /// adjacent destinations only when gathering. Advice groups adjacent source ranges independently
  /// of destination order.
  class UsedRangeCursor final {
  public:
    /// Create an exhausted cursor with no dataset attached.
    UsedRangeCursor() = default;
    /// Return the next coalesced range or no value at exhaustion, rejecting zero or oversized chunk
    /// limits.
    [[nodiscard]] std::optional<UsedRange> next(std::size_t limit = read_chunk_bytes);

    /// Check whether traversal has exhausted its source.
    [[nodiscard]] bool empty() const noexcept { return source_ == nullptr; }

  private:
    friend class CompiledDataset;
    /// Borrows the dataset whose index and layout remain valid throughout traversal.
    const CompiledDataset* source_ = nullptr;
    /// Borrows the ordered read descriptors supplied when the cursor was created.
    std::span<const CompiledImageRead> reads_;
    /// Gives the output spacing in bytes between consecutive label rows.
    std::size_t label_pitch_ = 0;
    /// Identifies the current position in the read descriptor span.
    std::size_t image_ = 0;
    /// Tracks the byte position within a partially emitted image or label row.
    std::size_t offset_ = 0;
    /// Processes requested labels before advancing to the pixel pass.
    ReadSection section_ = ReadSection::Pixels;
    /// Allows source-only coalescing and skipping adjacent duplicates for page advice.
    bool advice_ = false;
    /// Skip empty labels and redundant advice reads and transition between sections or to
    /// exhaustion.
    void normalize();
  };

  /// Create a borrowing cursor for image reads, optionally including labels with the supplied byte
  /// pitch.
  [[nodiscard]] UsedRangeCursor used_ranges(std::span<const CompiledImageRead>,
                                            std::optional<std::size_t> label_pitch = {},
                                            bool advice = false) const;
  /// Advise or prefault the mapped physical extent behind a logical range, skipping raw storage.
  void prepare_range(const UsedRange&, bool prefault = false) const;
  /// Compute the upper bound on gather chunks for a maximum batch including optional label rows.
  [[nodiscard]] static std::size_t gather_chunks(std::size_t images, std::size_t image_stride,
                                                 std::size_t label_pitch = 0);

  /// Describes a bounded caller-owned target and its synchronous byte writer.
  struct ImageDestination {
    /// Carries the opaque state passed to each destination write.
    void* context;
    /// Limits the writable interval in bytes from the batch origin.
    std::size_t capacity;
    /// Writes a borrowed byte slice at the requested destination offset.
    void (*write)(void*, std::size_t, std::span<const std::byte>);
    /// Optionally exposes host memory for direct rendering of projected rows.
    std::byte* host = nullptr;
    /// Adapt a writable span to a bounded destination backed by direct memory copies.
    [[nodiscard]] static ImageDestination memory(std::span<std::byte>);
  };

  /// Gather a logical range into a checked callback destination.
  void gather_range(const UsedRange&, ImageDestination) const;
  /// Read a logical interval with positioned I/O, returning false on cancellation with possible
  /// partial destination writes.
  [[nodiscard]] bool read_range(const UsedRange&, std::span<std::byte> destination,
                                std::stop_token = {}) const;
  /// Validate every image and destination before issuing page advice and cancellable batch gathers.
  [[nodiscard]] bool read_images_to(std::span<const CompiledImageRead>, ImageDestination,
                                    const std::atomic<bool>&, bool prefault = false) const;
  /// Read selected images into a writable span and return false when cancellation is observed.
  [[nodiscard]] bool read_images(std::span<const CompiledImageRead> reads,
                                 std::span<std::byte> destination,
                                 const std::atomic<bool>& cancelled, bool prefault = false) const;

private:
  /// Route a validated range through projected, mapped or positioned reads while honoring the stop
  /// token.
  bool gather_range(const UsedRange&, ImageDestination, bool positioned, std::stop_token) const;
  friend struct detail::MigrationInput;
  /// Admit storage and load the resident index, returning an error code for mapping failure.
  [[nodiscard]] static std::expected<CompiledDataset, std::error_code> try_open(
      CompiledFile&, std::size_t image_limit, AccessPattern, const CompiledDatasetOpenOptions&);
  /// Read trusted index entries, enforce image limits and accumulate counts with bounded
  /// cancellation points.
  void load_index(std::size_t image_limit, AccessPattern, const CompiledDatasetOpenOptions&,
                  const common::io::FileHandle* migration = nullptr);
  /// Records the source name retained during admission.
  std::filesystem::path path_;
  /// Keeps local file data addressable for borrowed payload views.
  mmltk::common::io::MappedFile mapping_;
  /// Owns tensor split access when metadata and pixels share one tensor object.
  std::shared_ptr<const tensor::Object> object_;
  /// Retains the external RGB source for a projected dataset.
  std::shared_ptr<const ProjectedImages> projection_;
  /// Stores the versioned logical dataset description used by readers.
  mmltk::backend::data::FileHeader header_{};
  /// Owns a resident copy of all slot descriptors for demand access.
  std::vector<ImageEntry> image_entries_;
  /// Caches validated section offsets, strides and limits.
  FileLayout layout_;
  /// Counts slots whose flags permit dataset reads.
  std::size_t eligible_count_ = 0;
  /// Totals labels reported by the admitted index.
  std::size_t label_count_ = 0;
  /// Totals encoded mask runs reported by image entries.
  std::size_t run_count_ = 0;
  /// Shares class and joint metadata with annotation readers.
  std::shared_ptr<const catalog::ClassCatalog> catalog_;
};
}  // namespace mmltk::backend::data
