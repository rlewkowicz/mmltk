#pragma once
#include <cstddef>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include "compiled/compiled_block_target.h"
#include "common/io/file_digest.h"
#include "common/io/file_memory.h"
#include "common/io/scoped_fd.h"
#include "common/types/cancellation_observation.h"

namespace mmltk::backend::data {
namespace tensor {
struct Manifest;
class Object;
}  // namespace tensor

namespace detail {
/// Normalize an absolute output location while rejecting empty, root and symbolic link
/// destinations.
[[nodiscard]] std::filesystem::path publication_path(const std::filesystem::path&);
/// Reject equal or nested compilation paths using both lexical names and resolved filesystem
/// identities.
void protect_compilation_paths(const std::filesystem::path&, const std::filesystem::path&);
/// Require every admitted storage destination to be disjoint from the protected path.
void protect_destinations(const tensor::Destinations&, const std::filesystem::path&);

/// Serialize publication at one output name while preserving the observed directory and coordinator
/// identities.
class PublicationLock final {
public:
  /// Take an exclusive nonblocking sibling lock, allowing an alias only for cache preflight without
  /// granting write access.
  explicit PublicationLock(const std::filesystem::path&, bool cache_preflight = false);

  /// Borrow the normalized path protected by this lock.
  [[nodiscard]] const std::filesystem::path& output() const noexcept { return output_; }

  /// Reject aliases and any change to the name lock, output directory or coordinator.
  void check() const;
  /// Create or verify the destination directory and pin it for relative operations.
  void prepare_directory();
  /// Remove only the unchanged empty output when no coordinator is present.
  void retire_empty();

  /// Check whether the output directory is currently pinned.
  [[nodiscard]] bool present() const noexcept { return directory_.get() >= 0; }

  /// Borrow the pinned directory descriptor or obtain a negative value when absent.
  [[nodiscard]] int directory() const noexcept { return directory_.get(); }

  /// Check that a named entry still denotes the pinned directory.
  [[nodiscard]] bool owns(const std::filesystem::path&) const noexcept;

private:
  /// Open the output as a directory without following its final symlink.
  void pin_directory();
  /// Keep the normalized public name stable through publication.
  std::filesystem::path output_;
  /// Protect the identity of the sibling lock file across replacements.
  common::io::FilePublicationLock name_;
  /// Hold the exclusive filesystem lock until this transaction ends.
  common::io::ScopedFd lock_;
  /// Keep the original output directory open for identity comparisons.
  common::io::FileHandle directory_;
  /// Remember the original coordinator snapshot or its absence.
  std::optional<common::io::FileSnapshot> coordinator_;
  /// Keep preflight aliases ineligible for publication even if their spelling changes.
  bool aliased_{};
};

/// Lock the coordinator directory separately from its name and keep durable work recoverable until
/// commit.
class DirectPublication final {
public:
  /// Borrow an active publication lock and establish exclusive access to the coordinator directory.
  explicit DirectPublication(PublicationLock&);
  /// Recheck both the name lock and the open directory before changing storage.
  void check() const;

  /// Borrow the root where publication evidence and split links are installed.
  [[nodiscard]] const std::filesystem::path& root() const noexcept { return root_; }

  /// Create, validate and synchronize the intent before returning its borrowed descriptor.
  [[nodiscard]] int write_intent(tensor::Manifest&, common::concurrency::CancellationObservation);
  /// Stage the checked successor, source validations and any required predecessor evidence before
  /// commit.
  void stage(tensor::Manifest&, const tensor::Object* prior,
             common::concurrency::CancellationObservation,
             std::function_ref<void(std::size_t)> check_source);
  /// Publish the staged coordinator after final checks and return the installed file snapshot.
  [[nodiscard]] common::io::FileSnapshot commit(common::concurrency::CancellationObservation);

private:
  /// Borrow the destination lock for the entire transaction.
  PublicationLock& owner_;
  /// Retain the exact directory path for identity revalidation.
  std::filesystem::path root_;
  /// Locate the initial durable description of this attempt.
  std::filesystem::path intent_;
  /// Locate the staged successor or displaced predecessor after exchange.
  std::filesystem::path pending_;
  /// Locate evidence connecting this publication to its predecessor.
  std::filesystem::path transition_;
  /// Use the successor's member identity to correlate recovery records.
  std::string token_;
  /// Hold the directory lock and descriptor through the commit boundary.
  common::io::FileHandle directory_;
  /// Keep the original intent record open until publication completes.
  common::io::FileHandle journal_;
  /// Retain the prepared final coordinator descriptor for verification.
  common::io::FileHandle staging_;
  /// Remember the durable intent's identity before preparing the final record.
  common::io::FileSnapshot journal_snapshot_{};
  /// Bind the expected coordinator contents to the staged file.
  common::io::FileSnapshot final_snapshot_{};
  /// Retain evidence of a predecessor transition when replacing an existing generation.
  std::optional<common::io::FileSnapshot> proof_;
  /// Remember symbolic link snapshots for rechecking the split namespace.
  std::map<std::filesystem::path, common::io::FileSnapshot> links_;
};
}  // namespace detail
}  // namespace mmltk::backend::data
