#pragma once
#include "storage_reservation.h"
#include "common/io/file_memory.h"
#include "common/types/cancellation_observation.h"
#include <cstddef>
#include "common/io/staging_directory.h"
#include "common/io/file_digest.h"
#include <optional>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <sys/types.h>

namespace mmltk::backend::data::detail {
/// Owns a temporary output, its storage reservation and the identity needed to publish or remove it
/// safely.
class StagedArtifact final {
public:
  /// Selects the rename and durability policy for the staged name.
  enum class Publication {
    /// Renames with replacement semantics and leaves directory synchronization to the caller.
    Rename,
    /// Renames with replacement semantics and synchronizes the destination directory afterward.
    RenameAndSync,
    /// Uses the atomic publication helper. Directory-relative use requires no overwrite.
    DurableReplace
  };
  /// Constructs an empty owner with no pending cleanup.
  StagedArtifact() = default;
  /// Prohibits two owners from publishing the same staging node.
  StagedArtifact(const StagedArtifact&) = delete;
  /// Prevents duplication of the output descriptor and allocation promise.
  StagedArtifact& operator=(const StagedArtifact&) = delete;
  /// Transfers cleanup, file identity and reserved storage together.
  StagedArtifact(StagedArtifact&&) noexcept;
  /// Discards the current output before taking over another staged node.
  StagedArtifact& operator=(StagedArtifact&&) noexcept;
  /// Removes an unpublished temporary only if it still names the pinned node.
  ~StagedArtifact();
  /// Reserves promised bytes and creates a unique output. Keep a supplied directory descriptor
  /// alive through publication or discard.
  [[nodiscard]] static StagedArtifact create(StorageReservationPool&,
                                             const std::filesystem::path& destination,
                                             std::uint64_t promised, std::string_view description,
                                             std::string_view suffix = ".tmp.XXXXXX",
                                             mode_t mode = 0644, int directory = -1);

  /// Borrows the construction handle while it remains open. Reconcile physical writes with the
  /// promise.
  [[nodiscard]] mmltk::common::io::FileHandle& file() noexcept { return file_; }

  /// Inspects the current file handle without taking ownership.
  [[nodiscard]] const mmltk::common::io::FileHandle& file() const noexcept { return file_; }

  /// Returns the temporary path established at creation.
  [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

  /// Grows the promise before preallocating bytes and reconciles observed blocks on success.
  void preallocate(std::size_t bytes);
  /// Adjusts the promise and length, preallocating the entire nonempty output.
  void resize(std::size_t bytes, std::string_view description);
  /// Changes logical length with cancellation support and charges only the observed backing on
  /// success.
  void resize_sparse(std::size_t bytes, std::uint64_t* syscalls = nullptr,
                     common::concurrency::CancellationObservation = {});
  /// Reserves and allocates the pages covering one byte range.
  void allocate_range(std::size_t offset, std::size_t bytes);
  /// Admits uncovered pages in one transaction. Partial allocation failure retains the growth
  /// promise until reconciliation or release.
  void allocate_ranges(std::span<const common::io::FileHandle::Range>,
                       common::concurrency::CancellationObservation = {},
                       std::uint64_t* syscalls = nullptr);
  /// Punches one byte range and reports whether reclamation was supported.
  [[nodiscard]] bool reclaim_range(std::size_t offset, std::size_t bytes);
  /// Punches normalized ranges and drops known backing for fully punched pages. Failure invalidates
  /// knowledge conservatively.
  [[nodiscard]] bool reclaim_ranges(std::span<const common::io::FileHandle::Range>,
                                    common::concurrency::CancellationObservation = {},
                                    std::uint64_t* syscalls = nullptr);
  /// Settles the existing promise against the file's current physical blocks.
  void reconcile();
  /// Records a snapshot and trades the open descriptor for a minimal inaccessible mapping that pins
  /// identity.
  void close();
  /// Maps a nonempty prefix of the unchanged file and retires its descriptor. The returned address
  /// remains owned here.
  [[nodiscard]] void* map(std::size_t bytes, int protection, int flags);

  /// Borrows the current mapping, which may only serve as an identity pin.
  [[nodiscard]] const common::io::MappedByteRegion& mapping() const noexcept { return mapping_; }

  /// Returns the sealed snapshot after verifying the staging name and file still match.
  [[nodiscard]] common::io::FileSnapshot sealed_snapshot() const;
  /// Checks staging identity and cancellation before rename. Directory-relative publication needs
  /// the same parent and supports no-overwrite only for durable replacement. Directory
  /// synchronization can fail after installation.
  void publish(const std::filesystem::path& destination,
               mmltk::common::concurrency::CancellationObservation,
               Publication = Publication::DurableReplace, bool overwrite = true);

private:
  /// Couples physical mutations to positive knowledge of allocated pages.
  struct Mutation {
    /// Serializes backing changes, range bookkeeping and reservation settlement.
    std::mutex mutex;
    /// Disjoint half-open spans known to be backed. Unrecorded pages may also have backing.
    std::map<std::size_t, std::size_t> occupied;
  };

  /// Checks the temporary name against the identity held by a descriptor or mapping.
  [[nodiscard]] bool unchanged() const noexcept;
  /// Selects the opened bucket, borrowed directory or working directory for relative operations.
  [[nodiscard]] int parent() const noexcept;
  /// Unlinks a matching temporary if required and drops every backing resource.
  void discard() noexcept;
  /// Releases descriptors and promised storage, optionally retaining a published payload mapping.
  void release_backing(bool keep_mapping) noexcept;
  /// Withdraws block credit and clears every known interval under the mutation lock.
  void forget_allocation_locked();
  /// Measures allocated blocks while the promise remains charged and returns the reconciled byte
  /// count.
  [[nodiscard]] std::uint64_t reconcile_locked();
  /// Cuts a half-open interval out of known backing using prepared nodes for splits.
  void forget_range(std::size_t begin, std::size_t end,
                    std::map<std::size_t, std::size_t>& prepared);
  /// Merges a backed interval with its neighbors using preallocated node storage.
  void occupy_range(std::size_t begin, std::size_t end,
                    std::map<std::size_t, std::size_t>& prepared);
  /// Movable ownership of the mutation lock and known backed intervals.
  std::unique_ptr<Mutation> mutation_;
  /// Accounts for bytes still promised to this output on its filesystem.
  StorageReservationPool::Reservation allocation_;
  /// Staging path used for diagnostics and snapshot verification.
  std::filesystem::path path_;
  /// Name used relative to the selected parent for identity and rename operations.
  std::string temporary_;
  /// Original filesystem identity checked before publication and cleanup.
  common::io::StagedNode node_;
  /// Pins either mapped output bytes or a sealed file object.
  common::io::MappedByteRegion mapping_;
  /// File metadata captured before the construction descriptor retires.
  std::optional<common::io::FileSnapshot> sealed_;
  /// Arms identity-checked removal while this temporary remains unpublished.
  bool cleanup_ = false;
  /// Borrowed staging directory, or a negative value for ordinary paths.
  int directory_ = -1;
  /// Owned parent descriptor for two-component cache names.
  common::io::FileHandle bucket_;
  /// Open construction handle retired by mapping, closing or publication.
  mmltk::common::io::FileHandle file_;
};
}  // namespace mmltk::backend::data::detail
