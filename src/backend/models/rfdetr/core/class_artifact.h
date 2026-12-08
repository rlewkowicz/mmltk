#pragma once
#include "src/backend/models/rfdetr/contract/deployment.h"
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
#include "src/backend/models/rfdetr/core/class_layout.h"
#include "src/common/io/file_digest.h"
#include "src/common/io/file_memory.h"
namespace mmltk::backend::models::rfdetr {
// The automatic bundle and the independently selected descriptor are distinct inputs.
[[nodiscard]] std::array<std::filesystem::path, 3> class_artifact_paths(const std::filesystem::path& artifact);
[[nodiscard]] std::array<std::filesystem::path, 4> class_artifact_paths(const std::filesystem::path& artifact, std::filesystem::path descriptor);
// Named identities, including absent descriptors, captured under the bundle read lock.
struct ClassArtifactSnapshot final {
 std::filesystem::path artifact_path, descriptor_path, descriptor_entry;
 mmltk::common::io::FileSnapshot artifact;
 std::optional<mmltk::common::io::FileSnapshot> companion{}, descriptor{};
 auto operator<=>(const ClassArtifactSnapshot&) const = default;
 [[nodiscard]] static ClassArtifactSnapshot Read(const std::filesystem::path&, const std::filesystem::path& = {}, std::stop_token = {});
};
// Immutable evidence for the exact input consumed by a format-specific owner.
// This is not a source-path lifetime lock. Rebind checks do no hashing or parsing.
class ClassArtifactAdmission final {
public:
 explicit ClassArtifactAdmission(const std::filesystem::path& artifact, const std::filesystem::path& descriptor = {}, std::shared_ptr<const mmltk::common::io::FileDigests> admitted_file = {},
  std::stop_token stop = {}, bool include_md5 = false);
 // Admit a verified prepared bundle, including the verified absence of its companion.
 ClassArtifactAdmission(mmltk::common::io::FileDigests file, const std::filesystem::path& artifact, const std::optional<mmltk::common::io::DigestedFileContents>& companion, std::stop_token stop);
 [[nodiscard]] const std::optional<mmltk::common::io::Sha256Digest>& companion_digest() const noexcept { return companion_digest_; }
 [[nodiscard]] const std::optional<mmltk::common::io::Sha256Digest>& descriptor_digest() const noexcept { return descriptor_digest_; }
 [[nodiscard]] const ModelClassDescriptor* companion_descriptor() const noexcept { return companion_digest_ ? &descriptors_.front() : nullptr; }
 [[nodiscard]] const std::filesystem::path& artifact_path() const noexcept { return snapshot_.artifact_path; }
 [[nodiscard]] const std::filesystem::path& descriptor_path() const noexcept { return snapshot_.descriptor_path; }
 [[nodiscard]] const std::shared_ptr<const mmltk::common::io::FileDigests>& file() const noexcept { return file_; }
 [[nodiscard]] std::vector<RfdetrNamedOutputRole> output_roles() const;
 [[nodiscard]] std::optional<RfdetrOutputContract> output_contract() const;
 [[nodiscard]] std::optional<DeploymentArtifactFact> deployment(std::optional<DeploymentArtifactFact> embedded = {}) const;
 [[nodiscard]] ModelClassLayout Resolve(std::size_t output_width, const std::optional<ModelClassLayout>& embedded, std::stop_token stop = {}) const;
 // Publication holds a different output lock. Compare named snapshots without nesting bundle locks.
 void RequireNamedSourcesUnchanged(std::stop_token stop = {}) const;
 void RequireUnchanged(std::stop_token stop = {}) const;
 [[nodiscard]] bool Matches(const std::filesystem::path& artifact, const std::filesystem::path& descriptor = {}, std::stop_token stop = {}) const;

private:
 friend struct ArtifactEvidence;
 [[nodiscard]] bool Matches(const ClassArtifactSnapshot&) const;
 void AdmitDescriptors(
  const std::filesystem::path& artifact, const std::filesystem::path& descriptor, const std::optional<mmltk::common::io::DigestedFileContents>* verified_companion, std::stop_token);
 std::optional<mmltk::common::io::FilePublicationLock> lock_;
 ClassArtifactSnapshot snapshot_;
 std::optional<mmltk::common::io::Sha256Digest> companion_digest_, descriptor_digest_;
 std::shared_ptr<const mmltk::common::io::FileDigests> file_;
 std::vector<ModelClassDescriptor> descriptors_;
};
// One selection generation, including external ONNX tensors or admitted calibration inputs.
struct ArtifactEvidence final {
 std::shared_ptr<const ClassArtifactAdmission> proof;
 std::function<void(std::stop_token)> verify_sources;
 ArtifactEvidence(std::shared_ptr<const ClassArtifactAdmission> primary = {}, std::function<void(std::stop_token)> verify = {})
     : proof(std::move(primary)), verify_sources(std::move(verify)) {}
 // Preserve both pathname selections when they refer to the same admitted generation.
 [[nodiscard]] bool BindSelection(const std::filesystem::path& artifact, const std::filesystem::path& descriptor, std::stop_token);
 void RetainSource(ArtifactEvidence source);
 void RetainOnnxFiles(const std::map<std::filesystem::path, common::io::FileSnapshot>& files, const std::optional<DeploymentArtifactFact>& deployment);
 // A parsed graph can legitimately have no embedded or selected deployment fact.
 [[nodiscard]] const std::optional<DeploymentArtifactFact>* InspectedOnnxDeployment() const;
 [[nodiscard]] std::size_t onnx_file_count() const noexcept { return onnx_ ? onnx_->size() : 0; }
 void RequireNamedSourcesUnchanged(std::stop_token stop) const;
 void RequireUnchanged(std::stop_token stop) const;
private:
 struct OnnxFile {
  common::io::FileSnapshot snapshot;
  std::shared_ptr<const std::optional<DeploymentArtifactFact>> inspected;
 };
 using OnnxFiles = std::map<std::filesystem::path, OnnxFile>;
 std::shared_ptr<const OnnxFiles> onnx_;
 std::vector<std::shared_ptr<const ClassArtifactAdmission>> upstream_;
 void MergeOnnx(std::shared_ptr<const OnnxFiles>);
 void RequireExpandedSources(std::stop_token stop) const;
};
}  // namespace mmltk::backend::models::rfdetr
