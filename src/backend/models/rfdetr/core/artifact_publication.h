#pragma once
#include <exception>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <stop_token>
#include "src/backend/models/rfdetr/contract/class_layout.h"
#include "src/common/io/file_digest.h"
#include "src/common/io/staging_directory.h"
#include "src/common/io/file_memory.h"
namespace mmltk::backend::models::rfdetr {
class ClassArtifactAdmission;
class ArtifactPublicationCancelled : public std::runtime_error {
public:
 ArtifactPublicationCancelled() : std::runtime_error("RF-DETR artifact publication cancelled") {}
};
// Complete retirement after a failed operation. Physical cleanup takes precedence over cancellation.
[[noreturn]] inline void retire_failed_artifact(std::exception_ptr operation, std::function_ref<void()> retire) {
 try { retire(); }
 catch (...) {
  const auto retirement = std::current_exception();
  try { std::rethrow_exception(operation); }
  catch (const ArtifactPublicationCancelled&) { std::rethrow_exception(retirement); }
 }
 std::rethrow_exception(operation);
}
// Include every destination, automatic companion and lock in collision admission.
void require_distinct_artifact_paths(std::span<const std::filesystem::path> inputs,
                                     std::span<const std::filesystem::path> artifacts,
                                     std::span<const std::filesystem::path> additional_outputs = {});
struct ArtifactDestination final {
 std::filesystem::path path;
 common::io::FilePublicationLock lock;
 std::optional<common::io::FileSnapshot> artifact,companion,artifact_link,companion_link;
 [[nodiscard]] static ArtifactDestination Observe(const std::filesystem::path&, std::stop_token stop = {});
};
// Owns the named artifact and automatic-companion replacement transaction.
// Producers serialize directly to staged_artifact(), then validate before Publish.
class ClassArtifactPublication final {
public:
 struct InstalledBundle final {
  common::io::FileDigests file;
  std::optional<common::io::DigestedFileContents> companion;
  [[nodiscard]] std::shared_ptr<const ClassArtifactAdmission> Admit(const std::filesystem::path&, std::stop_token) &&;
 };
 explicit ClassArtifactPublication(const std::filesystem::path& destination, const std::filesystem::path& explicit_descriptor = {}, std::optional<ArtifactDestination> observed = {}, std::stop_token stop = {});
 [[nodiscard]] const std::filesystem::path& staged_artifact() const noexcept { return staged_; }
 [[nodiscard]] const std::optional<ModelClassDescriptor>& previous_descriptor() const noexcept { return previous_descriptor_; }
 // Stable prior source admission; release the lease before staged production.
 [[nodiscard]] mmltk::common::io::ScopedFd LockPreviousArtifact() const;
 [[nodiscard]] const std::filesystem::path& previous_artifact_path() const noexcept { return destination_; }
 // A supplied digest authenticates staged bytes before replacing either destination.
 void Publish(std::optional<ModelClassDescriptor> companion = {}, std::function_ref<bool()> cancel_requested = [] { return false; },
              std::function_ref<void()> verify_sources = [] {}, InstalledBundle* installed = nullptr, const common::io::Sha256Digest* expected_sha256 = nullptr);
 // Copy the admitted inode and publish its already bound automatic companion.
 void PublishCopy(const ClassArtifactAdmission&, std::function_ref<void()> verify = []{});

private:
 void Commit(const ModelClassDescriptor*, std::function_ref<bool()> cancelled, std::function_ref<void()> verify_sources, InstalledBundle* installed = nullptr);
 ArtifactDestination previous_;
 std::stop_token stop_;
 std::filesystem::path destination_, companion_, staged_;
 void RequirePreviousUnchanged() const;
 std::optional<mmltk::common::io::StagingDirectory> staging_;
 std::optional<ModelClassDescriptor> previous_descriptor_;
 bool published_ = false;
};
}  // namespace mmltk::backend::models::rfdetr
