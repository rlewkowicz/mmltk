#include "detail/class_artifact_files.h"
#include <vector>
#include <array>
#include "src/backend/models/rfdetr/core/artifact_publication.h"
#include "src/backend/models/rfdetr/core/class_layout.h"
#include "src/backend/models/rfdetr/core/class_artifact.h"
namespace mmltk::backend::models::rfdetr {
namespace io = mmltk::common::io;
namespace {
bool same_path(const std::filesystem::path& first, const std::filesystem::path& second) {
 if (io::resolved_file_entry(first)==io::resolved_file_entry(second)) return true;
 if (std::filesystem::weakly_canonical(std::filesystem::absolute(first))==std::filesystem::weakly_canonical(std::filesystem::absolute(second))) return true;
 return std::filesystem::exists(first) && std::filesystem::exists(second) && std::filesystem::equivalent(first, second);
}
}  // namespace
void require_distinct_artifact_paths(std::span<const std::filesystem::path> inputs, std::span<const std::filesystem::path> artifacts,
                                     std::span<const std::filesystem::path> additional_outputs) {
 std::vector<std::filesystem::path> protected_paths(inputs.begin(), inputs.end());
 const auto destination = [&](const std::filesystem::path& path) {
  if (std::filesystem::is_symlink(path) && !std::filesystem::exists(path))
   throw std::invalid_argument("artifact destination is a dangling symlink: " + path.string());
  if (std::filesystem::exists(path) && !std::filesystem::is_regular_file(path))
   throw std::invalid_argument("artifact destination must be a regular file: " + path.string());
  for (const auto& existing : protected_paths) {
   if (!existing.empty() && same_path(path, existing))
    throw std::invalid_argument("artifact path collision: " + path.string() + " and " + existing.string());
  }
  protected_paths.push_back(path);
 };
 for (const auto& artifact : artifacts) {
  if (artifact.empty()) continue;
  destination(artifact);
  destination(class_companion_path(artifact));
  destination(artifact.string() + ".classes.lock");
 }
 for (const auto& path:additional_outputs) destination(path);
}
ArtifactDestination ArtifactDestination::Observe(const std::filesystem::path& destination) {
 auto selected=detail::class_artifact_lock(destination);
 const auto lease=detail::lock_class_artifact(selected,false);
 const auto name=io::resolved_file_entry(destination);
 const auto path=selected.anchored_directory()/name.filename();
 const auto companion=class_companion_path(path);
 ArtifactDestination observation{name,selected,io::FileSnapshot::ReadIfRegular(path),io::FileSnapshot::ReadIfRegular(companion),
                                io::FileSnapshot::ReadSymbolicLink(path),io::FileSnapshot::ReadSymbolicLink(companion)};
 selected.RequireUnchanged();
 return observation;
}
ClassArtifactPublication::ClassArtifactPublication(const std::filesystem::path& destination, const std::filesystem::path& explicit_descriptor,std::optional<ArtifactDestination> observed)
    : previous_(observed?std::move(*observed):ArtifactDestination::Observe(destination)) {
 if (io::resolved_file_entry(destination)!=previous_.path) throw std::runtime_error("publication differs from observed destination");
 if (!explicit_descriptor.empty() && (same_path(explicit_descriptor,class_companion_path(previous_.path)) || same_path(explicit_descriptor,previous_.path)))
  throw std::invalid_argument("publication would modify the selected class descriptor");
 {
  const auto admission=detail::lock_class_artifact(previous_.lock,false,true);
  destination_=previous_.lock.anchored_directory()/previous_.path.filename();
  companion_=class_companion_path(destination_);
  RequirePreviousUnchanged();
  if (previous_.companion) {
   if (!previous_.artifact) throw std::invalid_argument("class companion has no artifact");
   previous_descriptor_ = detail::read_class_descriptor(companion_);
   if (previous_descriptor_->artifact_sha256 != io::sha256_hex(io::sha256_file(destination_))) throw std::invalid_argument("existing class companion does not match artifact");
  }
 }
 staging_.emplace(destination_, ".", ".classes-XXXXXX", "stage RF-DETR artifact");
 staged_ = staging_->path() / "artifact" / destination_.filename();
 std::filesystem::create_directory(staged_.parent_path());
}
io::ScopedFd ClassArtifactPublication::LockPreviousArtifact() const {
 auto lease = detail::lock_class_artifact(previous_.lock, false);
 RequirePreviousUnchanged();
 return lease;
}
void ClassArtifactPublication::RequirePreviousUnchanged() const {
 previous_.lock.RequireUnchanged();
 if (io::FileSnapshot::ReadSymbolicLink(destination_)!=previous_.artifact_link || io::FileSnapshot::ReadSymbolicLink(companion_)!=previous_.companion_link)
  throw std::runtime_error("artifact destination link changed during publication");
 if (previous_.artifact)
  previous_.artifact->RequireUnchanged(destination_);
 else if (std::filesystem::exists(destination_))
  throw std::runtime_error("artifact appeared during publication");
 if (previous_.companion)
  previous_.companion->RequireUnchanged(companion_);
 else if (std::filesystem::exists(companion_))
  throw std::runtime_error("companion appeared during publication");
}
void ClassArtifactPublication::Publish(std::optional<ModelClassDescriptor> descriptor, std::function_ref<bool()> cancelled,std::function_ref<void()> verify_sources) {
 if (published_) throw std::logic_error("RF-DETR artifact already published");
 if (cancelled()) throw ArtifactPublicationCancelled{};
 if (descriptor) descriptor->artifact_sha256 = io::sha256_hex(io::sha256_file(staged_));
 Commit(descriptor ? &*descriptor : nullptr, cancelled,verify_sources);
}
void ClassArtifactPublication::PublishCopy(const ClassArtifactAdmission& source, std::stop_token stop,std::function_ref<void()> verify) {
 if (published_) throw std::logic_error("RF-DETR artifact already published");
 const std::array inputs{source.artifact_path(),class_companion_path(source.artifact_path()),source.descriptor_path(),std::filesystem::path(source.artifact_path().string()+".classes.lock")};
 require_distinct_artifact_paths(inputs,std::array{previous_.path});
 source.RequireUnchanged(stop);
 const auto file = io::FileHandle::open_nonblocking(source.artifact_path());
 source.file()->snapshot.RequireUnchanged(file.get(),source.artifact_path());
 std::filesystem::copy_file("/proc/self/fd/" + std::to_string(file.get()), staged_);
 source.RequireUnchanged(stop);
 Commit(source.companion_descriptor(), [&] { return stop.stop_requested(); }, [&] { verify(); source.RequireNamedSourcesUnchanged(stop); });
}
void ClassArtifactPublication::Commit(const ModelClassDescriptor* descriptor, std::function_ref<bool()> cancelled,std::function_ref<void()> verify_sources) {
 const auto checkpoint = [&] {
  previous_.lock.RequireUnchanged();
  if (cancelled()) throw ArtifactPublicationCancelled{};
 };
 io::FileHandle::open_readonly(staged_.string()).sync_data();
 const auto staged_descriptor = staging_->path() / "classes.json";
 if (descriptor) {
  const auto encoded = encode_class_descriptor(*descriptor);
  auto output = io::FileHandle::create_output(staged_descriptor.string(), encoded.size());
  output.pwrite_all(encoded.data(), encoded.size(), 0);
  output.sync_data();
 }
 const auto commit_lock = detail::lock_class_artifact(previous_.lock, true);
 checkpoint();
 verify_sources();
 RequirePreviousUnchanged();
 const auto old_artifact = staging_->path() / "previous-artifact";
 const auto old_descriptor = staging_->path() / "previous-classes";
 bool backed_artifact = false, backed_descriptor = false, installed_artifact = false, installed_descriptor = false;
 try {
  if (previous_.artifact) {
   std::filesystem::rename(destination_, old_artifact);
   backed_artifact = true;
  }
  checkpoint();
  if (previous_.companion) {
   std::filesystem::rename(companion_, old_descriptor);
   backed_descriptor = true;
  }
  checkpoint();
  std::filesystem::rename(staged_, destination_);
  installed_artifact = true;
  checkpoint();
  if (descriptor) {
   std::filesystem::rename(staged_descriptor, companion_);
   installed_descriptor = true;
  }
  checkpoint();
  io::sync_parent_directory(destination_);
  checkpoint();
  published_ = true;
 } catch (...) {
  try {
   if (installed_descriptor) std::filesystem::remove(companion_);
   if (installed_artifact) std::filesystem::remove(destination_);
   if (backed_artifact) std::filesystem::rename(old_artifact, destination_);
   if (backed_descriptor) std::filesystem::rename(old_descriptor, companion_);
   io::sync_parent_directory(destination_);
  } catch (...) {
   staging_->published();
   throw std::runtime_error("RF-DETR publication rollback failed; previous bundle retained at " + (previous_.path.parent_path()/staging_->path().filename()).string());
  }
  throw;
 }
}
}  // namespace mmltk::backend::models::rfdetr
