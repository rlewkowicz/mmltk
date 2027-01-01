#pragma once
#include <exception>
#include <cstddef>
#include <string>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <stop_token>
#include "backend/models/rfdetr/contract/class_layout.h"
#include "common/io/file_digest.h"
#include "common/io/staging_directory.h"
#include "common/io/file_memory.h"

namespace mmltk::backend::models::rfdetr {
class ClassArtifactAdmission;
/// Write the full payload, synchronize staged data and return the still-open file.
[[nodiscard]] common::io::FileHandle stage_artifact_bytes(const std::string& path,
                                                          std::span<const std::byte> bytes);

/// Signals cooperative cancellation while acquiring or installing a model artifact.
class ArtifactPublicationCancelled : public std::runtime_error {
public:
  /// Construct the cancellation diagnostic used throughout publication.
  ArtifactPublicationCancelled() : std::runtime_error("RF-DETR artifact publication cancelled") {}
};

/// Run retirement and rethrow the operation failure, preferring a retirement error over
/// cancellation.
[[noreturn]] inline void retire_failed_artifact(std::exception_ptr operation,
                                                std::function_ref<void()> retire) {
  try {
    retire();
  } catch (...) {
    const auto retirement = std::current_exception();
    try {
      std::rethrow_exception(operation);
    } catch (const ArtifactPublicationCancelled&) {
      std::rethrow_exception(retirement);
    }
  }
  std::rethrow_exception(operation);
}

/// Reject output collisions with inputs, artifact companions, lock entries or other destinations.
void require_distinct_artifact_paths(
    std::span<const std::filesystem::path> inputs, std::span<const std::filesystem::path> artifacts,
    std::span<const std::filesystem::path> additional_outputs = {});

/// Records destination identities before staging so competing changes can be detected.
struct ArtifactDestination final {
  /// Resolved directory entry selected for installation.
  std::filesystem::path path;
  /// Publication lock identity shared by the model and its companion.
  common::io::FilePublicationLock lock;
  /// Prior primary file snapshot, absent for a new artifact.
  std::optional<common::io::FileSnapshot> artifact;
  /// Previous descriptor file identity when one exists.
  std::optional<common::io::FileSnapshot> companion;
  /// Observed symbolic link at the primary path, if any.
  std::optional<common::io::FileSnapshot> artifact_link;
  /// Symbolic link identity for the metadata destination.
  std::optional<common::io::FileSnapshot> companion_link;
  /// Capture both targets and links under a cancellable shared lock.
  [[nodiscard]] static ArtifactDestination Observe(const std::filesystem::path&,
                                                   std::stop_token stop = {});
};

/// Stages a model and optional class descriptor for one verified installation with rollback.
class ClassArtifactPublication final {
public:
  /// Returns digest evidence for the installed model and its metadata.
  struct InstalledBundle final {
    /// Digest and file identity bound to the newly installed primary file.
    common::io::FileDigests file;
    /// Descriptor bytes and digest when a companion was installed.
    std::optional<common::io::DigestedFileContents> companion;
    /// Consume installed evidence to create shared admission for the given path, honoring
    /// cancellation.
    [[nodiscard]] std::shared_ptr<const ClassArtifactAdmission> Admit(const std::filesystem::path&,
                                                                      std::stop_token) &&;
  };

  /// Prepare private staging after checking destination identity and any existing companion against
  /// its model.
  explicit ClassArtifactPublication(const std::filesystem::path& destination,
                                    const std::filesystem::path& explicit_descriptor = {},
                                    std::optional<ArtifactDestination> observed = {},
                                    std::stop_token stop = {});

  /// Borrow the private path where the caller must produce the new artifact.
  [[nodiscard]] const std::filesystem::path& staged_artifact() const noexcept { return staged_; }

  /// Borrow previously verified descriptor data while this publication is alive.
  [[nodiscard]] const std::optional<ModelClassDescriptor>& previous_descriptor() const noexcept {
    return previous_descriptor_;
  }

  /// Acquire the shared lease and recheck the prior bundle. Release the lease before producing
  /// the replacement, which requires exclusive access for publication.
  [[nodiscard]] mmltk::common::io::ScopedFd LockPreviousArtifact() const;

  /// Borrow the destination path for use while the previous bundle is protected.
  [[nodiscard]] const std::filesystem::path& previous_artifact_path() const noexcept {
    return destination_;
  }

  /// Verify optional expected bytes and sources before installing once, rolling back interrupted
  /// changes.
  void Publish(
      std::optional<ModelClassDescriptor> companion = {},
      std::function_ref<bool()> cancel_requested = [] { return false; },
      std::function_ref<void()> verify_sources = [] {}, InstalledBundle* installed = nullptr,
      const common::io::Sha256Digest* expected_sha256 = nullptr);
  /// Copy the admitted primary and its implicit companion, rechecking all selected sources before
  /// installation.
  void PublishCopy(const ClassArtifactAdmission&, std::function_ref<void()> verify = [] {});

private:
  /// Install staged entries under exclusive ownership, retaining backups if rollback itself fails.
  void Commit(const ModelClassDescriptor*, std::function_ref<bool()> cancelled,
              std::function_ref<void()> verify_sources, InstalledBundle* installed = nullptr);
  /// Original bundle observation checked again before replacement.
  ArtifactDestination previous_;
  /// Cooperative cancellation request observed during staging and commit.
  std::stop_token stop_;
  /// Primary path receiving the staged model.
  std::filesystem::path destination_;
  /// Metadata path replaced or retired with the model.
  std::filesystem::path companion_;
  /// Private output path awaiting successful publication.
  std::filesystem::path staged_;
  /// Reject changed targets, links and newly appeared destination entries.
  void RequirePreviousUnchanged() const;
  /// Owns temporary artifacts and displaced files until publication completes.
  std::optional<mmltk::common::io::StagingDirectory> staging_;
  /// Decoded prior metadata retained for callers preserving class semantics.
  std::optional<ModelClassDescriptor> previous_descriptor_;
  /// Successful installation prevents reuse of this publication object.
  bool published_ = false;
};
}  // namespace mmltk::backend::models::rfdetr
