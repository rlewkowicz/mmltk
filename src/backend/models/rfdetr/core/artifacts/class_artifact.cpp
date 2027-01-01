#include "class_artifact.h"
#include "detail/class_artifact_files.h"
#include "artifact_publication.h"
#include "pch_std.h"
#include "frameworks/process/subprocess_utils.h"
#include "pch_linux.h"

namespace mmltk::backend::models::rfdetr {
/// Shared snapshot, lock and digest support for class metadata admission.
namespace io = mmltk::common::io;
/// Filesystem paths and directory entries used for artifact selection.
namespace fs = std::filesystem;

namespace {
/// Append .classes.lock to the complete artifact filename.
fs::path class_lock_path(fs::path artifact) {
  artifact += ".classes.lock";
  return artifact;
}

/// Raise publication cancellation when the stop token is signalled.
void check_stop(std::stop_token stop) {
  if (stop.stop_requested())
    throw ArtifactPublicationCancelled{};
}
}  // namespace

bool ArtifactEvidence::BindSelection(const fs::path& artifact, const fs::path& descriptor,
                                     std::stop_token stop) {
  if (!proof)
    return false;
  check_stop(stop);
  const auto primary_path = fs::absolute(artifact);
  const auto descriptor_path = descriptor.empty() ? fs::path{} : fs::absolute(descriptor);
  const auto same_names = [&](const auto& candidate) {
    return candidate->artifact_path() == primary_path &&
           candidate->descriptor_path() == descriptor_path;
  };
  if (same_names(proof))
    return true;
  if (const auto prior = std::ranges::find_if(upstream_, same_names); prior != upstream_.end()) {
    if (!proof->Matches((*prior)->snapshot_))
      return false;
    proof->RequireNamedSourcesUnchanged(stop);
    (*prior)->RequireUnchanged(stop);
    std::swap(proof, *prior);
    return true;
  }
  if (!proof->Matches(artifact, descriptor, stop))
    return false;
  auto alias =
      std::make_shared<const ClassArtifactAdmission>(artifact, descriptor, proof->file(), stop);
  if (!proof->Matches(alias->snapshot_))
    return false;
  proof->RequireNamedSourcesUnchanged(stop);
  alias->RequireNamedSourcesUnchanged(stop);
  upstream_.push_back(std::exchange(proof, std::move(alias)));
  return true;
}

void ArtifactEvidence::BindSuppliedSelection(const fs::path& artifact, const fs::path& descriptor,
                                             std::stop_token stop, const char* mismatch) {
  if (proof && !BindSelection(artifact, descriptor, stop))
    throw std::runtime_error(mismatch);
  RequireNamedSourcesUnchanged(stop);
}

bool ArtifactEvidence::SourcesMatch(std::stop_token stop, Verification verification) const {
  try {
    if (verification == Verification::NamedSources)
      RequireNamedSourcesUnchanged(stop);
    else
      RequireUnchanged(stop);
    return true;
  } catch (const ArtifactPublicationCancelled&) {
    throw;
  } catch (const std::runtime_error&) {
    return false;  // A fresh admission distinguishes changed files from a genuine read failure.
  }
}

void ArtifactEvidence::MergeOnnx(std::shared_ptr<const OnnxFiles> incoming) {
  if (!incoming || incoming == onnx_)
    return;
  if (!onnx_) {
    onnx_ = std::move(incoming);
    return;
  }
  std::shared_ptr<OnnxFiles> merged;
  for (const auto& [path, file] : *incoming) {
    const auto old = onnx_->find(path);
    if (old != onnx_->end()) {
      if (old->second.snapshot != file.snapshot)
        throw std::runtime_error("ONNX inspections disagree about " + path.string());
      if (old->second.inspected && file.inspected && *old->second.inspected != *file.inspected)
        throw std::runtime_error("ONNX inspections disagree about deployment for " + path.string());
      if (old->second.inspected || !file.inspected)
        continue;
    }
    if (!merged)
      merged = std::make_shared<OnnxFiles>(*onnx_);
    merged->insert_or_assign(path, file);
  }
  if (merged)
    onnx_ = std::move(merged);
}

void ArtifactEvidence::RetainOnnxFiles(const std::map<fs::path, io::FileSnapshot>& files,
                                       const std::optional<DeploymentArtifactFact>& deployment) {
  const auto primary = files.find(proof->artifact_path());
  if (primary == files.end() || primary->second != proof->file()->snapshot)
    throw std::runtime_error("ONNX primary differs from admitted graph");
  auto parsed = std::make_shared<OnnxFiles>();
  const auto inspected = std::make_shared<const std::optional<DeploymentArtifactFact>>(deployment);
  for (const auto& [path, snapshot] : files)
    parsed->emplace_hint(parsed->end(), path,
                         OnnxFile{snapshot, path == primary->first ? inspected : nullptr});
  MergeOnnx(std::move(parsed));
}

const std::optional<DeploymentArtifactFact>* ArtifactEvidence::InspectedOnnxDeployment() const {
  if (!proof || !onnx_)
    return nullptr;
  const auto found = onnx_->find(proof->artifact_path());
  return found != onnx_->end() && found->second.snapshot == proof->file()->snapshot
             ? found->second.inspected.get()
             : nullptr;
}

void ArtifactEvidence::RetainSource(ArtifactEvidence source) {
  MergeOnnx(std::move(source.onnx_));
  const auto retain = [&](std::shared_ptr<const ClassArtifactAdmission> admitted) {
    if (admitted && admitted != proof && !std::ranges::contains(upstream_, admitted))
      upstream_.push_back(std::move(admitted));
  };
  retain(std::move(source.proof));
  for (auto& admitted : source.upstream_)
    retain(std::move(admitted));
  if (!source.verify_sources)
    return;
  if (!verify_sources)
    verify_sources = std::move(source.verify_sources);
  else
    verify_sources = [first = std::move(verify_sources),
                      second = std::move(source.verify_sources)](std::stop_token stop) {
      first(stop);
      second(stop);
    };
}

void ArtifactEvidence::RequireExpandedSources(std::stop_token stop) const {
  for (const auto& admitted : upstream_)
    admitted->RequireNamedSourcesUnchanged(stop);
  if (onnx_)
    for (const auto& [path, file] : *onnx_) {
      // Every inspected primary is checked by its retained class admission, including its lock and descriptors.
      if (file.inspected)
        continue;
      check_stop(stop);
      file.snapshot.RequireUnchanged(path);
    }
  if (verify_sources)
    verify_sources(stop);
  check_stop(stop);
}

void ArtifactEvidence::RequireNamedSourcesUnchanged(std::stop_token stop) const {
  if (proof)
    proof->RequireNamedSourcesUnchanged(stop);
  RequireExpandedSources(stop);
}

void ArtifactEvidence::RequireUnchanged(std::stop_token stop) const {
  if (proof)
    proof->RequireUnchanged(stop);
  RequireExpandedSources(stop);
}

std::array<fs::path, 3> class_artifact_paths(const fs::path& artifact) {
  return {artifact, class_companion_path(artifact), class_lock_path(artifact)};
}

std::array<fs::path, 4> class_artifact_paths(const fs::path& artifact, fs::path descriptor) {
  auto [primary, companion, lock] = class_artifact_paths(artifact);
  return {std::move(primary), std::move(companion), std::move(lock), std::move(descriptor)};
}

namespace detail {
io::FilePublicationLock class_artifact_lock(const fs::path& artifact) {
  return io::FilePublicationLock(class_lock_path(artifact),
                                 io::FilePublicationLock::Links::ExistingRegularTarget);
}

io::ScopedFd lock_class_artifact(const io::FilePublicationLock& selected, bool write,
                                 std::stop_token stop, bool create) {
  check_stop(stop);
  auto lock = selected.Open(create);
  try {
    if (lock.get() >= 0)
      frameworks::process::acquire_file_lock(lock.get(), write ? LOCK_EX : LOCK_SH, stop,
                                             selected.path().native());
  } catch (const frameworks::process::CapturedChildAborted& error) {
    selected.RequireUnchanged();
    if (error.reason() == frameworks::process::CapturedChildAbortReason::Cancelled)
      throw ArtifactPublicationCancelled{};
    throw;
  }
  selected.RequireUnchanged();
  check_stop(stop);
  return lock;
}

ModelClassDescriptor read_class_descriptor(const std::filesystem::path& path) {
  return decode_class_descriptor(
      io::DigestedFileContents::Read(path, kClassLayoutByteBudget).bytes);
}
}  // namespace detail

namespace {
/// Snapshot the required artifact plus any companion and explicitly selected descriptor.
ClassArtifactSnapshot capture(const fs::path& artifact, const fs::path& descriptor) {
  ClassArtifactSnapshot result{
    .artifact_path = fs::absolute(artifact),
    .descriptor_path = descriptor.empty() ? fs::path{} : fs::absolute(descriptor),
    .descriptor_entry = io::resolved_file_entry(descriptor),
    .artifact = io::FileSnapshot::Read(artifact)};
  const auto companion = class_companion_path(artifact);
  if (std::filesystem::exists(companion))
    result.companion = io::FileSnapshot::Read(companion);
  if (!descriptor.empty() && std::filesystem::exists(descriptor))
    result.descriptor = io::FileSnapshot::Read(descriptor);
  return result;
}
}  // namespace

ClassArtifactSnapshot ClassArtifactSnapshot::Read(const fs::path& artifact,
                                                  const fs::path& descriptor,
                                                  std::stop_token stop) {
  const auto selected = detail::class_artifact_lock(artifact);
  const auto lock = detail::lock_class_artifact(selected, false, stop);
  auto snapshot = capture(artifact, descriptor);
  selected.RequireUnchanged();
  check_stop(stop);
  return snapshot;
}

ClassArtifactAdmission::ClassArtifactAdmission(const std::filesystem::path& artifact,
                                               const std::filesystem::path& descriptor,
                                               std::shared_ptr<const io::FileDigests> admitted_file,
                                               std::stop_token stop, bool include_md5) {
  check_stop(stop);
  // Hash outside the bundle lock; snapshot equality rejects a concurrent publication.
  if (!admitted_file) {
    auto digest =
        io::try_file_digests(artifact, include_md5, [&] { return stop.stop_requested(); });
    if (!digest)
      throw ArtifactPublicationCancelled{};
    admitted_file = std::make_shared<const io::FileDigests>(std::move(*digest));
  }
  file_ = std::move(admitted_file);
  AdmitDescriptors(artifact, descriptor, nullptr, stop);
}

ClassArtifactAdmission::ClassArtifactAdmission(
    io::FileDigests file, const std::filesystem::path& artifact,
    const std::optional<io::DigestedFileContents>& companion, std::stop_token stop)
    : file_(std::make_shared<const io::FileDigests>(std::move(file))) {
  AdmitDescriptors(artifact, {}, &companion, stop);
}

void ClassArtifactAdmission::AdmitDescriptors(
    const std::filesystem::path& artifact, const std::filesystem::path& descriptor,
    const std::optional<io::DigestedFileContents>* verified_companion, std::stop_token stop) {
  check_stop(stop);
  lock_ = detail::class_artifact_lock(artifact);
  const auto lock = detail::lock_class_artifact(*lock_, false, stop);
  snapshot_ = capture(artifact, descriptor);
  if (file_->snapshot != snapshot_.artifact)
    throw std::runtime_error("artifact digest proof is stale");
  if (!descriptor.empty() && !snapshot_.descriptor)
    throw std::invalid_argument("missing selected class descriptor");
  if (verified_companion && verified_companion->has_value() != snapshot_.companion.has_value())
    throw std::runtime_error("class companion proof is stale");
  const auto digest = io::sha256_hex(file_->sha256);
  const auto admit = [&](const io::DigestedFileContents& contents,
                         const io::FileSnapshot& expected) {
    if (contents.file.snapshot != expected)
      throw std::runtime_error("class descriptor proof is stale");
    auto parsed = decode_class_descriptor(contents.bytes);
    if (parsed.artifact_sha256 != digest)
      throw std::invalid_argument("class descriptor does not match artifact digest");
    descriptors_.push_back(std::move(parsed));
    return contents.file.sha256;
  };
  const auto companion = class_companion_path(snapshot_.artifact_path);
  if (snapshot_.companion) {
    if (verified_companion)
      companion_digest_ = admit(verified_companion->value(), *snapshot_.companion);
    else
      companion_digest_ = admit(io::DigestedFileContents::Read(companion, kClassLayoutByteBudget),
                                *snapshot_.companion);
  }
  if (snapshot_.descriptor) {
    if (snapshot_.descriptor_entry == io::resolved_file_entry(companion) ||
        snapshot_.descriptor == snapshot_.companion) {
      if (snapshot_.descriptor != snapshot_.companion)
        throw std::runtime_error("selected class companion changed during admission");
      descriptor_digest_ = companion_digest_;
    } else
      descriptor_digest_ =
          admit(io::DigestedFileContents::Read(snapshot_.descriptor_path, kClassLayoutByteBudget),
                *snapshot_.descriptor);
  }
  RequireNamedSourcesUnchanged(stop);
}

std::optional<DeploymentArtifactFact> ClassArtifactAdmission::deployment(
    std::optional<DeploymentArtifactFact> embedded) const {
  for (const auto& descriptor : descriptors_)
    admit_artifact_fact(embedded, descriptor.deployment, "authoritative deployment facts disagree");
  return embedded;
}

std::optional<RfdetrOutputContract> ClassArtifactAdmission::output_contract() const {
  std::optional<RfdetrOutputContract> result;
  for (const auto& descriptor : descriptors_)
    admit_artifact_fact(result, descriptor.output_contract,
                        "authoritative output contracts disagree");
  return result;
}

std::vector<RfdetrNamedOutputRole> ClassArtifactAdmission::output_roles() const {
  return class_descriptor_output_roles(descriptors_);
}

void ClassArtifactAdmission::RequireUnchanged(std::stop_token stop) const {
  const auto lock = detail::lock_class_artifact(*lock_, false, stop);
  RequireNamedSourcesUnchanged(stop);
}

void ClassArtifactAdmission::RequireNamedSourcesUnchanged(std::stop_token stop) const {
  check_stop(stop);
  lock_->RequireUnchanged();
  if (snapshot_ != capture(snapshot_.artifact_path, snapshot_.descriptor_path))
    throw std::runtime_error("class artifact changed during model admission");
  check_stop(stop);
}

bool ClassArtifactAdmission::Matches(const fs::path& artifact, const fs::path& descriptor,
                                     std::stop_token stop) const {
  auto current = ClassArtifactSnapshot::Read(artifact, descriptor, stop);
  if (!current.descriptor_path.empty() && !current.descriptor)
    throw std::invalid_argument("missing selected class descriptor");
  return Matches(current);
}

bool ClassArtifactAdmission::Matches(const ClassArtifactSnapshot& current) const {
  if (io::resolved_file_entry(current.artifact_path) !=
          io::resolved_file_entry(snapshot_.artifact_path) ||
      current.descriptor_entry != snapshot_.descriptor_entry)
    return false;
  return snapshot_.artifact == current.artifact && snapshot_.companion == current.companion &&
         snapshot_.descriptor == current.descriptor;
}

ModelClassLayout ClassArtifactAdmission::Resolve(std::size_t width,
                                                 const std::optional<ModelClassLayout>& embedded,
                                                 std::stop_token stop) const {
  check_stop(stop);
  auto result = admit_artifact_class_layout(width, embedded, descriptors_);
  RequireUnchanged(stop);
  return result;
}
}  // namespace mmltk::backend::models::rfdetr
