#include "detail/class_artifact_files.h"
#include "pch_std.h"
#include "artifact_publication.h"
#include "class_layout.h"
#include "class_artifact.h"

namespace mmltk::backend::models::rfdetr {
/// Shared file handles, snapshots and durability primitives for bundle installation.
namespace io = mmltk::common::io;

io::FileHandle stage_artifact_bytes(const std::string& path, std::span<const std::byte> bytes) {
  auto file = io::FileHandle::create_output(path, bytes.size());
  file.pwrite_all(bytes.data(), bytes.size(), 0);
  file.sync_data();
  return file;
}

namespace {
/// Filesystem operations used to compare, move and restore output entries.
namespace fs = std::filesystem;

/// Reject dangling symlinks and existing nonregular destination targets.
void require_destination(const fs::path& path) {
  if (fs::is_symlink(path) && !fs::exists(path))
    throw std::invalid_argument("artifact destination is a dangling symlink: " + path.string());
  if (fs::exists(path) && !fs::is_regular_file(path))
    throw std::invalid_argument("artifact destination must be a regular file: " + path.string());
}

/// Tracks both a filesystem entry’s link and its resolved file.
struct ObservedEntry final {
  /// Regular file identity, empty if the entry did not exist.
  std::optional<io::FileSnapshot> target;
  /// Link metadata checked separately from the regular target.
  std::optional<io::FileSnapshot> link;

  /// Observe the file and symbolic link, checking suitability for a new destination.
  [[nodiscard]] static ObservedEntry Read(const fs::path& path) {
    ObservedEntry entry{io::FileSnapshot::ReadIfRegular(path),
                        io::FileSnapshot::ReadSymbolicLink(path)};
    if (!entry.target)
      require_destination(path);
    return entry;
  }

  /// Fail on link changes, a replaced target or a file appearing after observation.
  void RequireUnchanged(const fs::path& path, const char* appeared) const {
    if (io::FileSnapshot::ReadSymbolicLink(path) != link)
      throw std::runtime_error("artifact destination link changed during publication");
    if (target)
      target->RequireUnchanged(path);
    else if (fs::exists(path))
      throw std::runtime_error(appeared);
  }
};

/// Tracks installation and rollback for one member of an artifact bundle.
struct Installation final {
  /// Borrowed final path for this entry’s rename operations.
  const fs::path& destination;
  /// Private backup location for the displaced destination.
  fs::path displaced;
  /// Borrowed path of the candidate to install.
  const fs::path& staged;
  /// Open candidate handle, absent when removing an obsolete companion.
  const io::FileHandle* opened;
  /// Optional identity proof to rebind after the candidate rename.
  io::FileSnapshot* proof;
  /// An existing destination must be backed up before installation.
  bool had_previous;
  /// The previous entry is available at its backup path.
  bool backed_up = false;
  /// The candidate now occupies the destination and may need removal.
  bool installed = false;

  /// Move an existing entry aside before modifying the bundle.
  void Backup() {
    if (!had_previous)
      return;
    fs::rename(destination, displaced);
    backed_up = true;
  }

  /// Recheck the opened candidate and rename it into place when provided.
  void Install() {
    if (!opened)
      return;
    if (proof)
      proof->RequireUnchanged(opened->get(), staged);
    fs::rename(staged, destination);
    installed = true;
  }

  /// Refresh rename timestamps and reject other changes in installed file identity.
  void Bind() const {
    if (!proof)
      return;
    // A rename may change ctime alone. Check the named entry and the still-open staged inode together.
    const auto named = io::FileSnapshot::Read(opened->get(), destination);
    proof->changed_seconds = named.changed_seconds;
    proof->changed_nanoseconds = named.changed_nanoseconds;
    if (*proof != named)
      throw std::runtime_error("RF-DETR staged file changed during installation: " +
                               destination.string());
  }

  /// Remove this operation’s installed entry during rollback.
  void Remove() const {
    if (installed)
      fs::remove(destination);
  }

  /// Return a backed-up entry to its previous name.
  void Restore() const {
    if (backed_up)
      fs::rename(displaced, destination);
  }
};

/// Detect aliases through resolved entries, canonical paths and existing file equivalence.
bool same_path(const std::filesystem::path& first, const std::filesystem::path& second) {
  if (io::resolved_file_entry(first) == io::resolved_file_entry(second))
    return true;
  if (std::filesystem::weakly_canonical(std::filesystem::absolute(first)) ==
      std::filesystem::weakly_canonical(std::filesystem::absolute(second)))
    return true;
  return std::filesystem::exists(first) && std::filesystem::exists(second) &&
         std::filesystem::equivalent(first, second);
}
}  // namespace

void require_distinct_artifact_paths(std::span<const std::filesystem::path> inputs,
                                     std::span<const std::filesystem::path> artifacts,
                                     std::span<const std::filesystem::path> additional_outputs) {
  std::vector<std::filesystem::path> protected_paths(inputs.begin(), inputs.end());
  const auto destination = [&](const std::filesystem::path& path) {
    require_destination(path);
    for (const auto& existing : protected_paths) {
      if (!existing.empty() && same_path(path, existing))
        throw std::invalid_argument("artifact path collision: " + path.string() + " and " +
                                    existing.string());
    }
    protected_paths.push_back(path);
  };
  for (const auto& artifact : artifacts) {
    if (artifact.empty())
      continue;
    for (const auto& entry : class_artifact_paths(artifact))
      destination(entry);
  }
  for (const auto& path : additional_outputs)
    destination(path);
}

ArtifactDestination ArtifactDestination::Observe(const std::filesystem::path& destination,
                                                 std::stop_token stop) {
  auto selected = detail::class_artifact_lock(destination);
  const auto lease = detail::lock_class_artifact(selected, false, stop);
  const auto name = io::resolved_file_entry(destination);
  const auto path = selected.anchored_directory() / name.filename();
  const auto artifact = ObservedEntry::Read(path);
  const auto companion = ObservedEntry::Read(class_companion_path(path));
  ArtifactDestination observation{name,          selected,      artifact.target, companion.target,
                                  artifact.link, companion.link};
  selected.RequireUnchanged();
  return observation;
}

ClassArtifactPublication::ClassArtifactPublication(const std::filesystem::path& destination,
                                                   const std::filesystem::path& explicit_descriptor,
                                                   std::optional<ArtifactDestination> observed,
                                                   std::stop_token stop)
    : previous_(observed ? std::move(*observed) : ArtifactDestination::Observe(destination, stop)),
      stop_(stop) {
  if (io::resolved_file_entry(destination) != previous_.path)
    throw std::runtime_error("publication differs from observed destination");
  if (!explicit_descriptor.empty())
    require_distinct_artifact_paths(std::array{explicit_descriptor}, std::array{destination});
  {
    const auto admission = detail::lock_class_artifact(previous_.lock, false, stop_, true);
    destination_ = previous_.lock.anchored_directory() / previous_.path.filename();
    companion_ = class_companion_path(destination_);
    RequirePreviousUnchanged();
    if (previous_.companion) {
      if (!previous_.artifact)
        throw std::invalid_argument("class companion has no artifact");
      previous_descriptor_ = detail::read_class_descriptor(companion_);
      if (previous_descriptor_->artifact_sha256 != io::sha256_hex(io::sha256_file(destination_)))
        throw std::invalid_argument("existing class companion does not match artifact");
    }
  }
  staging_.emplace(destination_, ".", ".classes-XXXXXX", "stage RF-DETR artifact");
  staged_ = staging_->path() / "artifact" / destination_.filename();
  std::filesystem::create_directory(staged_.parent_path());
}

io::ScopedFd ClassArtifactPublication::LockPreviousArtifact() const {
  auto lease = detail::lock_class_artifact(previous_.lock, false, stop_);
  RequirePreviousUnchanged();
  return lease;
}

void ClassArtifactPublication::RequirePreviousUnchanged() const {
  previous_.lock.RequireUnchanged();
  ObservedEntry{previous_.artifact, previous_.artifact_link}.RequireUnchanged(
      destination_, "artifact appeared during publication");
  ObservedEntry{previous_.companion, previous_.companion_link}.RequireUnchanged(
      companion_, "companion appeared during publication");
}

std::shared_ptr<const ClassArtifactAdmission> ClassArtifactPublication::InstalledBundle::Admit(
    const std::filesystem::path& path, std::stop_token stop) && {
  return std::make_shared<const ClassArtifactAdmission>(std::move(file), path, companion, stop);
}

void ClassArtifactPublication::Publish(std::optional<ModelClassDescriptor> descriptor,
                                       std::function_ref<bool()> cancelled,
                                       std::function_ref<void()> verify_sources,
                                       InstalledBundle* installed,
                                       const io::Sha256Digest* expected_sha256) {
  if (published_)
    throw std::logic_error("RF-DETR artifact already published");
  if (stop_.stop_requested() || cancelled())
    throw ArtifactPublicationCancelled{};
  InstalledBundle bundle;
  if (descriptor || installed || expected_sha256) {
    auto digests =
        io::try_file_digests(staged_, false, [&] { return stop_.stop_requested() || cancelled(); });
    if (!digests)
      throw ArtifactPublicationCancelled{};
    if (expected_sha256 && digests->sha256 != *expected_sha256)
      throw std::runtime_error("staged artifact differs from its prepared payload");
    bundle.file = std::move(*digests);
    if (descriptor)
      descriptor->artifact_sha256 = io::sha256_hex(bundle.file.sha256);
  }
  Commit(descriptor ? &*descriptor : nullptr, cancelled, verify_sources,
         descriptor || installed || expected_sha256 ? &bundle : nullptr);
  if (installed)
    *installed = std::move(bundle);
}

void ClassArtifactPublication::PublishCopy(const ClassArtifactAdmission& source,
                                           std::function_ref<void()> verify) {
  if (published_)
    throw std::logic_error("RF-DETR artifact already published");
  const auto inputs = class_artifact_paths(source.artifact_path(), source.descriptor_path());
  require_distinct_artifact_paths(inputs, std::array{previous_.path});
  source.RequireUnchanged(stop_);
  const auto file = io::FileHandle::open_nonblocking(source.artifact_path());
  source.file()->snapshot.RequireUnchanged(file.get(), source.artifact_path());
  std::filesystem::copy_file("/proc/self/fd/" + std::to_string(file.get()), staged_);
  source.RequireUnchanged(stop_);
  Commit(
      source.companion_descriptor(), [] { return false; },
      [&] {
        verify();
        source.RequireNamedSourcesUnchanged(stop_);
      });
}

void ClassArtifactPublication::Commit(const ModelClassDescriptor* descriptor,
                                      std::function_ref<bool()> cancelled,
                                      std::function_ref<void()> verify_sources,
                                      InstalledBundle* installed) {
  const auto checkpoint = [&] {
    previous_.lock.RequireUnchanged();
    if (stop_.stop_requested() || cancelled())
      throw ArtifactPublicationCancelled{};
  };
  const auto primary = io::FileHandle::open_readonly(staged_.string());
  primary.sync_data();
  io::FileSnapshot private_primary{}, private_companion{};
  auto& primary_snapshot = installed ? installed->file.snapshot : private_primary;
  if (installed)
    primary_snapshot.RequireUnchanged(primary.get(), staged_);
  else
    primary_snapshot = io::FileSnapshot::Read(primary.get(), staged_);
  io::FileHandle companion;
  const auto staged_descriptor = staging_->path() / "classes.json";
  if (descriptor) {
    auto encoded = encode_class_descriptor(*descriptor);
    companion = stage_artifact_bytes(staged_descriptor.string(), std::as_bytes(std::span{encoded}));
    if (installed) {
      auto& proof = installed->companion.emplace();
      proof.file.snapshot = io::FileSnapshot::Read(companion.get(), staged_descriptor);
      proof.file.sha256 =
          io::sha256_bytes({reinterpret_cast<const std::uint8_t*>(encoded.data()), encoded.size()});
      proof.bytes = std::move(encoded);
    } else
      private_companion = io::FileSnapshot::Read(companion.get(), staged_descriptor);
  }
  std::array<Installation, 2> records{{
    {destination_, staging_->path() / "previous-artifact", staged_, &primary, &primary_snapshot,
     previous_.artifact.has_value()},
    {companion_, staging_->path() / "previous-classes", staged_descriptor,
     descriptor ? &companion : nullptr,
     descriptor ? (installed ? &installed->companion->file.snapshot : &private_companion) : nullptr,
     previous_.companion.has_value()},
  }};
  const auto commit_lock = detail::lock_class_artifact(previous_.lock, true, stop_);
  checkpoint();
  verify_sources();
  RequirePreviousUnchanged();
  try {
    for (auto& record : records) {
      record.Backup();
      checkpoint();
    }
    for (auto& record : records) {
      record.Install();
      checkpoint();
    }
    io::sync_parent_directory(destination_);
    checkpoint();
    for (const auto& record : records)
      record.Bind();
    published_ = true;
  } catch (...) {
    try {
      for (const auto& record : records | std::views::reverse)
        record.Remove();
      for (const auto& record : records)
        record.Restore();
      io::sync_parent_directory(destination_);
    } catch (...) {
      staging_->published();
      throw std::runtime_error(
          "RF-DETR publication rollback failed; previous bundle retained at " +
          (previous_.path.parent_path() / staging_->path().filename()).string());
    }
    throw;
  }
}
}  // namespace mmltk::backend::models::rfdetr
