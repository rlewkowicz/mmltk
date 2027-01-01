#pragma once
#include "backend/models/rfdetr/contract/class_layout.h"
#include "backend/models/rfdetr/contract/deployment.h"
#include <array>
#include <compare>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <memory>
#include <map>
#include <optional>
#include <stop_token>
#include <vector>
#include <utility>
#include "class_layout.h"
#include "common/io/file_digest.h"
#include "common/io/file_memory.h"

namespace mmltk::backend::models::rfdetr {
namespace detail {
/// Read and validate a bounded model class descriptor from disk.
[[nodiscard]] ModelClassDescriptor read_class_descriptor(const std::filesystem::path& path);
}  // namespace detail

/// List the primary model, class companion and shared publication lock paths. A separately selected
/// descriptor remains an independent input.
[[nodiscard]] std::array<std::filesystem::path, 3> class_artifact_paths(
    const std::filesystem::path& artifact);
/// Include an explicitly selected descriptor alongside the three standard artifact paths.
[[nodiscard]] std::array<std::filesystem::path, 4> class_artifact_paths(
    const std::filesystem::path& artifact, std::filesystem::path descriptor);

/// Captures file identities for the model and both potential metadata sources.
struct ClassArtifactSnapshot final {
  /// Absolute artifact path used to repeat the observation.
  std::filesystem::path artifact_path;
  /// Absolute explicit descriptor selection or an empty path.
  std::filesystem::path descriptor_path;
  /// Resolved descriptor entry used to distinguish aliases from changed selections.
  std::filesystem::path descriptor_entry;
  /// Snapshot of the required primary file.
  mmltk::common::io::FileSnapshot artifact;
  /// Implicit companion snapshot, absent if no companion exists.
  std::optional<mmltk::common::io::FileSnapshot> companion{};
  /// Explicit descriptor snapshot when the selected file exists.
  std::optional<mmltk::common::io::FileSnapshot> descriptor{};
  /// Compare observed names, resolved descriptor entry and all file snapshots.
  auto operator<=>(const ClassArtifactSnapshot&) const = default;
  /// Observe the complete selection under a cancellable publication lease.
  [[nodiscard]] static ClassArtifactSnapshot Read(const std::filesystem::path&,
                                                  const std::filesystem::path& = {},
                                                  std::stop_token = {});
};

/// Retain verified model and descriptor evidence without holding a lifetime lock on source paths.
class ClassArtifactAdmission final {
public:
  /// Reuse or compute artifact digests and admit matching metadata, optionally including MD5.
  explicit ClassArtifactAdmission(
      const std::filesystem::path& artifact, const std::filesystem::path& descriptor = {},
      std::shared_ptr<const mmltk::common::io::FileDigests> admitted_file = {},
      std::stop_token stop = {}, bool include_md5 = false);
  /// Recheck freshly installed primary and companion evidence without selecting another descriptor.
  /// Absence of a companion is also verified.
  ClassArtifactAdmission(mmltk::common::io::FileDigests file, const std::filesystem::path& artifact,
                         const std::optional<mmltk::common::io::DigestedFileContents>& companion,
                         std::stop_token stop);

  /// Borrow the optional SHA-256 of the implicit companion.
  [[nodiscard]] const std::optional<mmltk::common::io::Sha256Digest>& companion_digest()
      const noexcept {
    return companion_digest_;
  }

  /// Borrow the optional digest of the explicitly selected descriptor.
  [[nodiscard]] const std::optional<mmltk::common::io::Sha256Digest>& descriptor_digest()
      const noexcept {
    return descriptor_digest_;
  }

  /// Borrow decoded companion metadata or return null if absent.
  [[nodiscard]] const ModelClassDescriptor* companion_descriptor() const noexcept {
    return companion_digest_ ? &descriptors_.front() : nullptr;
  }

  /// Borrow the absolute path used for the admitted primary file.
  [[nodiscard]] const std::filesystem::path& artifact_path() const noexcept {
    return snapshot_.artifact_path;
  }

  /// Borrow the selected explicit descriptor path, possibly empty.
  [[nodiscard]] const std::filesystem::path& descriptor_path() const noexcept {
    return snapshot_.descriptor_path;
  }

  /// Access shared primary digest evidence retained by this admission.
  [[nodiscard]] const std::shared_ptr<const mmltk::common::io::FileDigests>& file() const noexcept {
    return file_;
  }

  /// Combine output names across admitted descriptors, rejecting conflicting assignments.
  [[nodiscard]] std::vector<RfdetrNamedOutputRole> output_roles() const;
  /// Return any supplied task contract, requiring agreement among descriptors.
  [[nodiscard]] std::optional<RfdetrOutputContract> output_contract() const;
  /// Reconcile embedded deployment evidence with all descriptor facts or throw on disagreement.
  [[nodiscard]] std::optional<DeploymentArtifactFact> deployment(
      std::optional<DeploymentArtifactFact> embedded = {}) const;
  /// Resolve a width-compatible class mapping and confirm the source bundle is still current.
  [[nodiscard]] ModelClassLayout Resolve(std::size_t output_width,
                                         const std::optional<ModelClassLayout>& embedded,
                                         std::stop_token stop = {}) const;
  /// Recheck lock identity and named file snapshots without acquiring another lease.
  void RequireNamedSourcesUnchanged(std::stop_token stop = {}) const;
  /// Acquire a shared lease before rechecking the admitted bundle, honoring cancellation.
  void RequireUnchanged(std::stop_token stop = {}) const;
  /// Compare a fresh path observation and reject a missing explicit descriptor.
  [[nodiscard]] bool Matches(const std::filesystem::path& artifact,
                             const std::filesystem::path& descriptor = {},
                             std::stop_token stop = {}) const;

private:
  friend struct ArtifactEvidence;
  /// Check resolved entry aliases and exact snapshots for all selected files.
  [[nodiscard]] bool Matches(const ClassArtifactSnapshot&) const;
  /// Validate descriptor bytes and their artifact digests under a shared lease.
  void AdmitDescriptors(
      const std::filesystem::path& artifact, const std::filesystem::path& descriptor,
      const std::optional<mmltk::common::io::DigestedFileContents>* verified_companion,
      std::stop_token);
  /// Publication lock identity retained for repeated admission checks.
  std::optional<mmltk::common::io::FilePublicationLock> lock_;
  /// Original selection against which later filesystem observations are compared.
  ClassArtifactSnapshot snapshot_;
  /// Verified digest of any automatically discovered class metadata.
  std::optional<mmltk::common::io::Sha256Digest> companion_digest_;
  /// Verified digest of the requested external class metadata.
  std::optional<mmltk::common::io::Sha256Digest> descriptor_digest_;
  /// Shared integrity proof for the admitted model bytes.
  std::shared_ptr<const mmltk::common::io::FileDigests> file_;
  /// Validated companion and selected descriptors used for fact reconciliation.
  std::vector<ModelClassDescriptor> descriptors_;
};

/// Tracks a primary artifact and upstream dependencies needed to verify derived outputs.
struct ArtifactEvidence final {
  /// Shared admission for the currently selected primary, if present.
  std::shared_ptr<const ClassArtifactAdmission> proof;
  /// Additional cancellable checks retained for external source dependencies.
  std::function<void(std::stop_token)> verify_sources;

  /// Retain an optional primary admission and custom source verifier.
  ArtifactEvidence(std::shared_ptr<const ClassArtifactAdmission> primary = {},
                   std::function<void(std::stop_token)> verify = {})
      : proof(std::move(primary)), verify_sources(std::move(verify)) {}

  /// Rebind equivalent artifact names and retain prior evidence, returning false for missing proof
  /// or a different selection.
  [[nodiscard]] bool BindSelection(const std::filesystem::path& artifact,
                                   const std::filesystem::path& descriptor, std::stop_token);
  /// Reject a supplied admission mismatch and recheck all named dependencies.
  void BindSuppliedSelection(const std::filesystem::path& artifact,
                             const std::filesystem::path& descriptor, std::stop_token stop,
                             const char* mismatch);
  /// Selects whether the primary source must be locked during verification.
  enum class Verification {
    /// Check observed names and identities without reacquiring the primary lease.
    NamedSources,
    /// Protect primary verification with a shared publication lock.
    Locked
  };
  /// Return false on runtime verification failure while propagating publication cancellation.
  [[nodiscard]] bool SourcesMatch(std::stop_token stop, Verification verification) const;
  /// Combine upstream admissions, ONNX dependencies and callbacks without duplicating shared
  /// proofs.
  void RetainSource(ArtifactEvidence source);
  /// Retain graph and external file snapshots only if the primary matches the admitted model.
  void RetainOnnxFiles(const std::map<std::filesystem::path, common::io::FileSnapshot>& files,
                       const std::optional<DeploymentArtifactFact>& deployment);
  /// Borrow the inspected deployment optional or return null without an inspection of this exact
  /// graph.
  [[nodiscard]] const std::optional<DeploymentArtifactFact>* InspectedOnnxDeployment() const;

  /// Count distinct retained ONNX paths, including external data.
  [[nodiscard]] std::size_t onnx_file_count() const noexcept { return onnx_ ? onnx_->size() : 0; }

  /// Revalidate the named primary and all expanded dependencies with stop checks.
  void RequireNamedSourcesUnchanged(std::stop_token stop) const;
  /// Lock and verify the primary before checking upstream and external data.
  void RequireUnchanged(std::stop_token stop) const;

private:
  /// Pairs a graph dependency with inspection evidence when it is a primary graph.
  struct OnnxFile {
    /// File identity observed during ONNX inspection.
    common::io::FileSnapshot snapshot;
    /// Shared deployment optional for inspected graphs, null for auxiliary data files.
    std::shared_ptr<const std::optional<DeploymentArtifactFact>> inspected;
  };

  /// Ordered path map used to merge ONNX file evidence.
  using OnnxFiles = std::map<std::filesystem::path, OnnxFile>;
  /// Shared immutable graph and external data observations.
  std::shared_ptr<const OnnxFiles> onnx_;
  /// Distinct admissions retained for prior model selections and conversion inputs.
  std::vector<std::shared_ptr<const ClassArtifactAdmission>> upstream_;
  /// Combine graph evidence, rejecting conflicting snapshots or deployment results.
  void MergeOnnx(std::shared_ptr<const OnnxFiles>);
  /// Check upstream admissions, external data and caller-provided verifiers, honoring cancellation.
  void RequireExpandedSources(std::stop_token stop) const;
};
}  // namespace mmltk::backend::models::rfdetr
