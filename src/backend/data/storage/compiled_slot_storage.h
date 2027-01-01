#pragma once
#include "detail/compiled_label_workspace.h"
#include "compiled/compiled_file_layout.h"
#include "common/types/cancellation_observation.h"
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <filesystem>
#include <functional>
#include "compile_pixel_workspace.h"
#include "common/io/file_digest.h"
#include <mutex>
#include <span>
#include <vector>

namespace mmltk::backend::data::detail {
class StagedArtifact;

/// Keep encoded image identity and conversion settings during tensor planning while the journal
/// stores labels and ordinals only.
struct TensorPixelSource final {
  /// Locate the source file to reopen during final tensor materialization.
  std::filesystem::path path;
  /// Detect any change to the admitted encoded bytes before reuse.
  common::io::Sha256Digest digest{};
  /// Record the expected byte count for storage and workspace checks.
  std::size_t encoded_bytes{};
  /// Keep the inspected image geometry and decoder selection.
  ImageHeader header;
  /// Reproduce the exact target shape and filtering choices at write time.
  CompilePixelPolicy policy;
};

/// Index source identities in the same order as the journal slots.
using TensorPixelSources = std::vector<TensorPixelSource>;

/// Borrow the staged file and assign logical slots before bounded file operations prepare physical
/// storage.
class CompiledSlotStorage final {
  struct Slot;
  struct PixelRun;

public:
  /// Keep one operation active and give a pixel writer exclusive access to a prepared slot.
  class PixelLease final {
  public:
    /// Create a handle with no active slot.
    PixelLease() = default;
    /// Transfer exclusive write access and clear the prior owner.
    PixelLease(PixelLease&&) noexcept;
    /// Release the current borrow before accepting another one.
    PixelLease& operator=(PixelLease&&) noexcept;
    /// End the operation and notify any writer drain waiting on this borrow.
    ~PixelLease();
    /// Forbid copying the exclusive pixel borrow.
    PixelLease(const PixelLease&) = delete;
    /// Require a move to transfer this writer's slot.
    PixelLease& operator=(const PixelLease&) = delete;

    /// Borrow the prepared float destination for the lifetime of this lease.
    [[nodiscard]] float* data() const noexcept { return data_; }

  private:
    friend class CompiledSlotStorage;
    /// Attach a counted operation and optional mapped pixel range to the owning storage.
    PixelLease(CompiledSlotStorage*, Slot*, float*);
    /// Return the slot's write permission and decrement the active borrower count once.
    void release() noexcept;
    /// Borrow the storage owner that must receive the final release.
    CompiledSlotStorage* owner_ = nullptr;
    /// Identify the exclusively writable slot when this operation holds pixels.
    Slot* slot_ = nullptr;
    /// Retain the prepared pixel address until the borrow ends.
    float* data_ = nullptr;
  };

  /// Serialize annotation changes for one image while holding its physical storage open.
  class LabelLease final {
  public:
    /// Move the slot lock and its operation guard into the new lease.
    LabelLease(LabelLease&&) noexcept = default;
    /// Transfer the new slot's label lock and storage custody together.
    LabelLease& operator=(LabelLease&&) noexcept;
    /// Prevent duplicating the exclusive label update.
    LabelLease(const LabelLease&) = delete;
    /// Prohibit copying another writer's lock over this one.
    LabelLease& operator=(const LabelLease&) = delete;
    /// Assign this record's permanent storage and write its labels with an optional ordinal base.
    void append(ImageEntry&, CompiledLabelWorkspace::OutputLease, std::uint64_t ordinal_base = 0);
    /// Verify the assigned slot and write the supplied annotation ranges into its reserved extent.
    void write(const ImageEntry&, CompiledLabelWorkspace::OutputLease,
               std::uint64_t ordinal_base = 0);
    /// Update stored instance ordinals using the supplied base and incomplete flag after checking
    /// record bounds.
    void settle_ordinals(const ImageEntry&, std::uint64_t base, bool incomplete);

  private:
    friend class CompiledSlotStorage;
    /// Adopt a counted operation and the selected slot's label lock.
    LabelLease(CompiledSlotStorage&, std::uint32_t, PixelLease, std::unique_lock<std::mutex>);
    /// Borrow the storage supplying the staged artifact and layout.
    CompiledSlotStorage* owner_;
    /// Keep label operations bound to the originally selected slot number.
    std::uint32_t index_;
    /// Hold the operation open until annotation access has ended.
    PixelLease custody_;
    /// Exclude concurrent label changes to the same entry.
    std::unique_lock<std::mutex> lock_;
  };

  /// Initialize run metadata from the file layout and optionally collect tensor sources without
  /// allocating pixels.
  CompiledSlotStorage(StagedArtifact&, const FileLayout&, TensorPixelSources* = nullptr);

  /// Indicate whether this writer records encoded identities for later tensor materialization.
  [[nodiscard]] bool planning() const noexcept { return sources_ != nullptr; }

  /// Hash and record the encoded source for a planned slot, rejecting updates after closure.
  void record_source(std::uint32_t, std::filesystem::path, std::span<const std::uint8_t>,
                     const CompilePixelWorkspacePlan&);
  /// Close admission and drain writers before releasing run mappings.
  ~CompiledSlotStorage();
  /// Keep run mappings and outstanding borrowers under one owner.
  CompiledSlotStorage(const CompiledSlotStorage&) = delete;
  /// Prevent replacing storage referenced by active slot operations.
  CompiledSlotStorage& operator=(const CompiledSlotStorage&) = delete;
  /// Reserve a logical slot under the metadata lock without preparing file pages.
  [[nodiscard]] std::uint32_t reserve_slot();
  /// Return a synchronized copy of the current physical layout.
  [[nodiscard]] FileLayout layout() const;
  /// Assign permanent pixel and label addresses under the allocator lock before submitting writes.
  void assign_record(std::uint32_t, ImageEntry&);
  /// Prepare file-backed pixel storage outside source and admission locks, skipping allocation
  /// during tensor planning.
  void prepare_pixels(std::uint32_t);
  /// Acquire exclusive writable pixels or reject a closed, unprepared or already borrowed slot.
  [[nodiscard]] PixelLease pixels(std::uint32_t);
  /// Hold a counted storage operation and lock this slot for annotation writes.
  [[nodiscard]] LabelLease labels(std::uint32_t);
  /// Close admission, wait for all borrowers and retire the physical run storage.
  void quiesce();
  /// After quiescence, check the settled layout and write the header, catalog and index with
  /// cancellable allocation and index writes.
  void write_metadata(const FileHeader&, std::span<const std::byte> catalog,
                      std::span<const ImageEntry> index,
                      common::concurrency::CancellationObservation);
  /// Write metadata after quiescence, call the supplied observers around data synchronization,
  /// verify metadata and close the staged file.
  void seal(const FileHeader&, std::span<const std::byte> catalog,
            std::span<const ImageEntry> index, common::concurrency::CancellationObservation,
            std::function_ref<void()> before_sync, std::function_ref<void()> after_sync);

private:
  /// Resolve the containing pixel run with the allocator lock held.
  [[nodiscard]] PixelRun& run_locked(std::uint32_t);
  /// Locate the indexed slot within its run while holding the storage mutex.
  [[nodiscard]] Slot& slot_locked(std::uint32_t);
  /// Count a valid operation before releasing the lock so quiescence cannot destroy its storage.
  [[nodiscard]] PixelLease operation(std::uint32_t);
  /// Bind the record to its slot and reserve annotation bytes under the allocator lock.
  void assign_record_locked(std::uint32_t, ImageEntry&);
  /// Borrow the file whose mappings and extents are managed here.
  StagedArtifact& artifact_;
  /// Append encoded source decisions to this optional caller-owned collection.
  TensorPixelSources* sources_;
  /// Protect the layout, slot population and borrower accounting.
  mutable std::mutex mutex_;
  /// Notify shutdown waiters when physical users return their operations.
  std::condition_variable changed_;
  /// Keep the evolving file offsets and total footprint.
  FileLayout layout_;
  /// Own stable run records and their mapped file regions.
  std::vector<std::unique_ptr<PixelRun>> runs_;
  /// Separate the initial dense population from subsequently appended run groups.
  const std::uint32_t initial_count_;
  /// Serialize physical mapping preparation without extending the metadata critical section.
  std::mutex preparation_;
  /// Count active file operations and exclusive write leases.
  std::size_t borrowers_ = 0;
  /// Refuse new slot operations once quiescence has begun.
  bool closed_ = false;
};
}  // namespace mmltk::backend::data::detail
