#include "src/backend/models/rfdetr/core/class_artifact.h"
#include "src/backend/models/rfdetr/core/detail/class_artifact_files.h"
#include "src/backend/models/rfdetr/core/artifact_publication.h"
#include "src/pch_std.h"
#include "src/pch_linux.h"
namespace mmltk::backend::models::rfdetr {
namespace io = mmltk::common::io;
namespace detail {
io::FilePublicationLock class_artifact_lock(const std::filesystem::path& artifact) { return io::FilePublicationLock(artifact.string()+".classes.lock",io::FilePublicationLock::Links::ExistingRegularTarget); }
io::ScopedFd lock_class_artifact(const io::FilePublicationLock& selected, bool write, bool create) {
 auto lock=selected.Open(create);
 if (lock.get()>=0) {
  int result;
  do { result=::flock(lock.get(),write?LOCK_EX:LOCK_SH); } while (result<0 && errno==EINTR);
  if (result<0) throw io::errno_error("lock RF-DETR bundle",selected.path().string());
 }
 selected.RequireUnchanged();
 return lock;
}
ModelClassDescriptor read_class_descriptor(const std::filesystem::path& path) { return decode_class_descriptor(io::DigestedFileContents::Read(path, kClassLayoutByteBudget).bytes); }
}  // namespace detail
namespace {
std::filesystem::path normalized(const std::filesystem::path& path) {
 if (path.empty()) return {};
 std::filesystem::path selected;
 for (const auto& part:std::filesystem::absolute(path)) if (part!=".") selected/=part;
 return selected;
}
ClassArtifactSnapshot capture(const std::filesystem::path& artifact, const std::filesystem::path& descriptor) {
 ClassArtifactSnapshot result{.artifact_path = normalized(artifact), .descriptor_path = normalized(descriptor), .artifact = io::FileSnapshot::Read(artifact)};
 const auto companion = class_companion_path(artifact);
 if (std::filesystem::exists(companion)) result.companion = io::FileSnapshot::Read(companion);
 if (!descriptor.empty() && std::filesystem::exists(descriptor)) result.descriptor = io::FileSnapshot::Read(descriptor);
 return result;
}
void check_stop(std::stop_token stop) {
 if (stop.stop_requested()) throw ArtifactPublicationCancelled{};
}
}  // namespace
ClassArtifactSnapshot ClassArtifactSnapshot::Read(const std::filesystem::path& artifact, const std::filesystem::path& descriptor) {
 const auto selected=detail::class_artifact_lock(artifact);
 const auto lock=detail::lock_class_artifact(selected,false);
 auto snapshot=capture(artifact, descriptor);
 selected.RequireUnchanged();
 return snapshot;
}
ClassArtifactAdmission::ClassArtifactAdmission(
 const std::filesystem::path& artifact, const std::filesystem::path& descriptor, std::shared_ptr<const io::FileDigests> admitted_file, std::stop_token stop, bool include_md5) {
 check_stop(stop);
 // Hash outside the bundle lock; snapshot equality rejects a concurrent publication.
 if (!admitted_file) {
  auto digest = io::try_file_digests(artifact, include_md5, [&] { return stop.stop_requested(); });
  if (!digest) throw ArtifactPublicationCancelled{};
  admitted_file = std::make_shared<const io::FileDigests>(std::move(*digest));
 }
 file_ = std::move(admitted_file);
 AdmitDescriptors(artifact, descriptor, nullptr, stop);
}
ClassArtifactAdmission::ClassArtifactAdmission(io::FileDigests file, const std::filesystem::path& artifact, const std::optional<io::DigestedFileContents>& companion, std::stop_token stop)
    : file_(std::make_shared<const io::FileDigests>(std::move(file))) {
 AdmitDescriptors(artifact, {}, &companion, stop);
}
void ClassArtifactAdmission::AdmitDescriptors(
 const std::filesystem::path& artifact, const std::filesystem::path& descriptor, const std::optional<io::DigestedFileContents>* verified_companion, std::stop_token stop) {
 check_stop(stop);
 lock_=detail::class_artifact_lock(artifact);
 const auto lock=detail::lock_class_artifact(*lock_,false);
 check_stop(stop);
 snapshot_ = capture(artifact, descriptor);
 if (file_->snapshot != snapshot_.artifact) throw std::runtime_error("artifact digest proof is stale");
 if (!descriptor.empty() && !snapshot_.descriptor) throw std::invalid_argument("missing selected class descriptor");
 if (verified_companion && verified_companion->has_value() != snapshot_.companion.has_value()) throw std::runtime_error("class companion proof is stale");
 const auto digest = io::sha256_hex(file_->sha256);
 const auto admit = [&](const io::DigestedFileContents& contents, const io::FileSnapshot& expected) {
  if (contents.file.snapshot != expected) throw std::runtime_error("class descriptor proof is stale");
  auto parsed = decode_class_descriptor(contents.bytes);
  if (parsed.artifact_sha256 != digest) throw std::invalid_argument("class descriptor does not match artifact digest");
  descriptors_.push_back(std::move(parsed));
  return contents.file.sha256;
 };
 const auto companion = class_companion_path(snapshot_.artifact_path);
 if (snapshot_.companion) {
  if (verified_companion)
   companion_digest_ = admit(verified_companion->value(), *snapshot_.companion);
  else
   companion_digest_ = admit(io::DigestedFileContents::Read(companion, kClassLayoutByteBudget), *snapshot_.companion);
 }
 if (snapshot_.descriptor) {
  if (snapshot_.descriptor_path == companion)
   descriptor_digest_ = companion_digest_;
  else
   descriptor_digest_ = admit(io::DigestedFileContents::Read(snapshot_.descriptor_path, kClassLayoutByteBudget), *snapshot_.descriptor);
 }
 RequireNamedSourcesUnchanged(stop);
 check_stop(stop);
}
std::optional<DeploymentArtifactFact> ClassArtifactAdmission::deployment(std::optional<DeploymentArtifactFact> embedded) const {
 for (const auto& descriptor : descriptors_) {
  if (!descriptor.deployment) continue;
  if (embedded && embedded != descriptor.deployment) throw std::invalid_argument("authoritative deployment facts disagree");
  embedded = descriptor.deployment;
 }
 return embedded;
}
std::optional<RfdetrOutputContract> ClassArtifactAdmission::output_contract() const {
 std::optional<RfdetrOutputContract> result;
 for (const auto& descriptor : descriptors_)
  if (descriptor.output_contract) {
   if (result && *result != *descriptor.output_contract) throw std::invalid_argument("authoritative output contracts disagree");
   result = descriptor.output_contract;
  }
 return result;
}
std::vector<RfdetrNamedOutputRole> ClassArtifactAdmission::output_roles() const { return class_descriptor_output_roles(descriptors_); }
void ClassArtifactAdmission::RequireUnchanged(std::stop_token stop) const {
 check_stop(stop);
 const auto lock=detail::lock_class_artifact(*lock_,false);
 RequireNamedSourcesUnchanged(stop);
}
void ClassArtifactAdmission::RequireNamedSourcesUnchanged(std::stop_token stop) const {
 check_stop(stop);
 lock_->RequireUnchanged();
 if (snapshot_ != capture(snapshot_.artifact_path, snapshot_.descriptor_path)) throw std::runtime_error("class artifact changed during model admission");
 check_stop(stop);
}
bool ClassArtifactAdmission::Matches(const std::filesystem::path& artifact, const std::filesystem::path& descriptor) const {
 auto current = ClassArtifactSnapshot::Read(artifact, descriptor);
 if (!current.descriptor_path.empty() && !current.descriptor) throw std::invalid_argument("missing selected class descriptor");
 if (io::resolved_file_entry(current.artifact_path)!=io::resolved_file_entry(snapshot_.artifact_path) ||
     io::resolved_file_entry(current.descriptor_path)!=io::resolved_file_entry(snapshot_.descriptor_path)) return false;
 current.artifact_path=snapshot_.artifact_path;
 current.descriptor_path=snapshot_.descriptor_path;
 return snapshot_==current;
}
ModelClassLayout ClassArtifactAdmission::Resolve(std::size_t width, const std::optional<ModelClassLayout>& embedded, std::stop_token stop) const {
 check_stop(stop);
 auto result = admit_artifact_class_layout(width, embedded, descriptors_);
 RequireUnchanged(stop);
 return result;
}
}  // namespace mmltk::backend::models::rfdetr
