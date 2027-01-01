#pragma once
#include "storage/staged_artifact.h"
#include "common/io/file_memory.h"
#include <cstddef>
#include <filesystem>
#include <string_view>
#include <span>
#include <sys/types.h>

namespace mmltk::backend::data::benchmark_internal {
/// Keeps fixed staging storage, mapping and reservation together after mapping closes the
/// construction descriptor.
class BenchmarkMappedArtifact final {
public:
  /// Creates and sizes temporary storage, skipping file creation for zero bytes.
  BenchmarkMappedArtifact(detail::StorageReservationPool&, const std::filesystem::path&,
                          std::size_t bytes, std::string_view description);
  /// Keeps staging inode and mapping ownership unique.
  BenchmarkMappedArtifact(const BenchmarkMappedArtifact&) = delete;
  /// Prevents copying physical publication rights.
  BenchmarkMappedArtifact& operator=(const BenchmarkMappedArtifact&) = delete;
  /// Writes within the fixed byte extent before mapping, rejecting overflow and later writes.
  void write(const void* source, std::size_t bytes, std::size_t offset);
  /// Establishes a single private read-only mapping borrowed from this owner.
  [[nodiscard]] const void* map_readonly();
  /// Establishes a single shared writable mapping borrowed from this owner.
  [[nodiscard]] void* map_writable();
  /// Checks for nonempty writable unpublished backing on the destination filesystem, requiring
  /// callers to serialize sealing and publication.
  [[nodiscard]] bool can_publish(const std::filesystem::path&) const;
  /// Replaces a bounded header, syncs mapped data and verifies the reopened inode and length before
  /// sealing.
  void seal_prefix(std::span<const std::byte>);
  /// Requires sealed eligible backing and transfers it once with cancellation checks.
  void publish(const std::filesystem::path&, mmltk::common::concurrency::CancellationObservation);

  /// Borrows the current staging path from the owned file.
  [[nodiscard]] const std::filesystem::path& path() const noexcept { return staged_.path(); }

private:
  /// Applies requested protection and flags once, rejecting repeated mapping.
  [[nodiscard]] void* map(int protection, int flags);
  /// Keeps file, mapping and reserved bytes under one lifetime.
  detail::StagedArtifact staged_;
  /// Defines the fixed byte limit for writing and mapping.
  std::size_t bytes_;
  /// Prevents descriptor writes and another mapping after map selection.
  bool mapped_ = false;
  /// Permits header changes only when write protection was requested.
  bool writable_ = false;
  /// Records successful synchronization and inode verification.
  bool sealed_ = false;
  /// Prevents further sealing or publication after transfer.
  bool published_ = false;
  /// Identifies the original filesystem for destination checks.
  dev_t device_ = 0;
  /// Identifies the backing file across mapping and reopening.
  ino_t inode_ = 0;
};
}  // namespace mmltk::backend::data::benchmark_internal
